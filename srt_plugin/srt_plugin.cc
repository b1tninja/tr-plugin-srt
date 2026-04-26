#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <ctime>
#include <cctype>
#include <cstdio>
#include <chrono>
#include <mutex>
#include <queue>
#include <set>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <algorithm>
#include <filesystem>
#include <system_error>

#include <boost/dll/alias.hpp>
#include <boost/log/trivial.hpp>

#include "plugin_manager/plugin_api.h"

#include <curl/curl.h>

#if !defined(_WIN32)
#include <sys/select.h>
#endif

namespace {

struct Job {
  std::string shortName;
  long talkgroupNum = 0;
  long startTime = 0; // epoch seconds
  std::string audioPath;
  /** Parent directory of `call_info.filename` / `call_info.converted` (same folder for that call in Trunk). */
  std::string callMediaDir;
  std::string audioType;
  int attempt = 0;
  std::int64_t nextAttemptAtMs = 0;
  /**
   * When non-empty, transcription is skipped and this SRT is only uploaded to trunk (retry after
   * transient network failure so we do not re-run Whisper).
   */
  std::string srt_cache;
};

static void strip_utf8_bom(std::string& s) {
  if (s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xEFu && static_cast<unsigned char>(s[1]) == 0xBBu &&
      static_cast<unsigned char>(s[2]) == 0xBFu) {
    s.erase(0, 3);
  }
}

/** SRT: at least one ` --> ` cue line, and not a WebVTT document (rejects wrong response_format). */
static bool srt_body_ok(const std::string& s) {
  if (s.find("-->") == std::string::npos) {
    return false;
  }
  size_t p = 0;
  while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\n' || s[p] == '\r')) {
    p++;
  }
  if (p + 6 <= s.size() && s.compare(p, 6, "WEBVTT") == 0) {
    return false;
  }
  return true;
}

static bool is_http_success(long code) { return code >= 200 && code < 300; }

static size_t write_to_string(void* ptr, size_t size, size_t nmemb, void* userdata) {
  auto* s = static_cast<std::string*>(userdata);
  s->append(static_cast<const char*>(ptr), size * nmemb);
  return size * nmemb;
}

static size_t write_header_to_string(char* buffer, size_t size, size_t nitems, void* userdata) {
  const size_t len = size * nitems;
  static_cast<std::string*>(userdata)->append(buffer, len);
  return len;
}

/** Global mutex for CURLSH (DNS) lock callbacks: same idea as `boost::mutex curl_share_mutex` in openmhz_uploader.cc. */
static std::mutex g_curl_share_mutex;
static void srt_curl_lock_cb(CURL*, curl_lock_data, curl_lock_access, void*) { g_curl_share_mutex.lock(); }
static void srt_curl_unlock_cb(CURL*, curl_lock_data, curl_lock_access, void*) { g_curl_share_mutex.unlock(); }

/**
 * libcurl `curl_multi` + wait loop, aligned with `plugins/openmhz_uploader/openmhz_uploader.cc`:
 * - Non-Windows: `select` + `switch (rc)` on the fdset (same control flow as OpenMHz; `rc == -1` does not call `curl_multi_perform`).
 * - Windows: `curl_multi_wait` (avoids building fd sets on Winsock; OpenMHz in-tree targets Linux only).
 * The job-queue mutex (`mu_`) is never held while this runs. `CURLSH` only shares DNS with short lock scope—same as other Trunk uploaders—not a hold across the full HTTP request.
 */
static void srt_curl_run_multi(CURLM* const multi_handle) {
  int still_running = 0;
  curl_multi_perform(multi_handle, &still_running);
  while (still_running) {
#if defined(_WIN32)
    long curl_timeo = -1;
    curl_multi_timeout(multi_handle, &curl_timeo);
    int wait_ms = 1000;
    if (curl_timeo >= 0) {
      wait_ms = static_cast<int>(curl_timeo);
      if (wait_ms > 1000) {
        wait_ms = 1000;
      }
      if (wait_ms < 0) {
        wait_ms = 1000;
      }
    }
    int numfds = 0;
    curl_multi_wait(multi_handle, nullptr, 0, wait_ms, &numfds);
    curl_multi_perform(multi_handle, &still_running);
#else
    struct timeval timeout;
    int rc;
    CURLMcode mc;
    fd_set fdread;
    fd_set fdwrite;
    fd_set fdexcep;
    int maxfd = -1;
    long curl_timeo = -1;
    FD_ZERO(&fdread);
    FD_ZERO(&fdwrite);
    FD_ZERO(&fdexcep);
    timeout.tv_sec = 1;
    timeout.tv_usec = 0;
    curl_multi_timeout(multi_handle, &curl_timeo);
    if (curl_timeo >= 0) {
      timeout.tv_sec = curl_timeo / 1000;
      if (timeout.tv_sec > 1) {
        timeout.tv_sec = 1;
      } else {
        timeout.tv_usec = (curl_timeo % 1000) * 1000;
      }
    }
    mc = curl_multi_fdset(multi_handle, &fdread, &fdwrite, &fdexcep, &maxfd);
    if (mc != CURLM_OK) {
      BOOST_LOG_TRIVIAL(warning) << "[SRT]\tcurl: curl_multi_fdset failed, code " << static_cast<int>(mc);
      break;
    }
    if (maxfd == -1) {
      struct timeval wait = {0, 100 * 1000};
      rc = select(0, nullptr, nullptr, nullptr, &wait);
    } else {
      rc = select(maxfd + 1, &fdread, &fdwrite, &fdexcep, &timeout);
    }
    switch (rc) {
    case -1:
      break;
    case 0:
    default:
      curl_multi_perform(multi_handle, &still_running);
      break;
    }
#endif
  }
}

/** True for typical WiFi / routing / server-unavailable conditions worth requeueing with backoff. */
static bool is_transient_curl_error(CURLcode c) {
  switch (c) {
  case CURLE_COULDNT_RESOLVE_HOST:
  case CURLE_COULDNT_CONNECT:
  case CURLE_OPERATION_TIMEDOUT:
  case CURLE_GOT_NOTHING:
  case CURLE_RECV_ERROR:
  case CURLE_SEND_ERROR:
  case CURLE_SSL_CONNECT_ERROR:
  case CURLE_PARTIAL_FILE:
    return true;
  default:
    return false;
  }
}

static bool is_transient_http_status(long code) {
  if (code == 408 || code == 429) {
    return true;
  }
  if (code == 502 || code == 503 || code == 504) {
    return true;
  }
  return false;
}

static int parse_retry_after_seconds(const std::string& hdr) {
  std::istringstream iss(hdr);
  std::string line;
  while (std::getline(iss, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    const std::size_t colon = line.find(':');
    if (colon == std::string::npos) {
      continue;
    }
    std::string name = line.substr(0, colon);
    for (char& c : name) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (name != "retry-after") {
      continue;
    }
    try {
      std::string rest = line.substr(colon + 1);
      std::size_t p = 0;
      while (p < rest.size() && (rest[p] == ' ' || rest[p] == '\t')) {
        ++p;
      }
      return std::stoi(rest.substr(p));
    } catch (...) {
    }
  }
  return 0;
}

static std::string file_basename(const std::string& p) {
  const std::string::size_type a = p.find_last_of("/\\");
  if (a == std::string::npos) {
    return p;
  }
  return p.substr(a + 1);
}

/** True if file exists, is a regular file, and has non-zero size. */
static bool is_readable_non_empty_file(const std::string& path) {
  if (path.empty()) {
    return false;
  }
  std::error_code ec;
  const std::filesystem::path p(path);
  if (!std::filesystem::is_regular_file(p, ec) || ec) {
    return false;
  }
  const auto sz = std::filesystem::file_size(p, ec);
  return !ec && sz > 0;
}

/** Parent directory of `call_info.converted` (same folder as the WAV, per Trunk’s `create_base_filename`). */
static std::string call_media_directory_from(const Call_Data_t& c) {
  namespace fs = std::filesystem;
  if (!c.converted.empty()) {
    return fs::path(c.converted).parent_path().string();
  }
  if (!c.filename.empty()) {
    return fs::path(c.filename).parent_path().string();
  }
  return {};
}

} // namespace

class Srt_Plugin : public Plugin_Api {
public:
  Srt_Plugin() = default;
  ~Srt_Plugin() override = default;

  // The default Plugin_Api::init() assigns the process-global `frequency_format` in
  // trunk-recorder/formatter.cc. Standalone plugin builds are not linked against
  // libtrunk-recorder, so that symbol stays undefined. This plugin does not use frequency
  // display formatting; provide our own init to avoid that unresolved reference.
  int init(Config *config, std::vector<Source *> sources, std::vector<System *> systems) override {
    (void)config;
    (void)sources;
    (void)systems;
    return 0;
  }

  int parse_config(json config_data) override {
    openai_api_key_ = config_data.value("openai_api_key", "");
    openai_base_url_ = config_data.value("openai_base_url", "https://api.openai.com/v1");
    openai_model_ = config_data.value("openai_model", "whisper-large-v3");
    openai_language_ = config_data.value("openai_language", std::string("en"));

    trunk_server_base_url_ = config_data.value("trunk_server_base_url", "");
    trunk_server_api_key_ = config_data.value("trunk_server_api_key", "");

    queue_max_ = config_data.value("queue_max", 512);
    retry_max_ = config_data.value("retry_max", 16);
    transcribe_concurrency_ = config_data.value("transcribe_concurrency", 12);
    if (transcribe_concurrency_ < 1) {
      transcribe_concurrency_ = 1;
    }
    if (transcribe_concurrency_ > 64) {
      transcribe_concurrency_ = 64;
    }

    BOOST_LOG_TRIVIAL(info) << "[SRT]\tModel: " << openai_model_;
    BOOST_LOG_TRIVIAL(info) << "[SRT]\tOpenAI language: "
                            << (openai_language_.empty() ? "(omit; use transcription server default)" : openai_language_);
    BOOST_LOG_TRIVIAL(info) << "[SRT]\tOpenAI transcriptions: response_format=srt (whisper-1 / OpenAPI); trunk upload uses that SRT body";
    BOOST_LOG_TRIVIAL(info) << "[SRT]\tOpenAI base URL: " << openai_base_url_;
    BOOST_LOG_TRIVIAL(info) << "[SRT]\tTrunk-server base URL: " << trunk_server_base_url_;
    BOOST_LOG_TRIVIAL(info) << "[SRT]\tQueue max: " << queue_max_;
    BOOST_LOG_TRIVIAL(info) << "[SRT]\tTranscribe concurrency (parallel HTTP to OpenAI/Whisper): " << transcribe_concurrency_;

    if (curl_share_) {
      curl_share_cleanup(curl_share_);
      curl_share_ = nullptr;
    }
    curl_share_ = curl_share_init();
    if (curl_share_ == nullptr) {
      BOOST_LOG_TRIVIAL(error) << "[SRT]\tcurl_share_init failed; continuing without shared DNS cache (same as a missing init in other uploaders)";
    } else {
      curl_share_setopt(curl_share_, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
      curl_share_setopt(curl_share_, CURLSHOPT_LOCKFUNC, srt_curl_lock_cb);
      curl_share_setopt(curl_share_, CURLSHOPT_UNLOCKFUNC, srt_curl_unlock_cb);
      curl_dns_ttl_ = 300;
    }
    return 0;
  }

  int start() override {
    stopping_.store(false);
    workers_.clear();
    workers_.reserve(static_cast<std::size_t>(transcribe_concurrency_));
    for (int i = 0; i < transcribe_concurrency_; ++i) {
      workers_.emplace_back([this, i]() { this->run_worker(i); });
    }
    BOOST_LOG_TRIVIAL(info) << "[SRT]\tstart: SRT plugin worker threads launched count=" << transcribe_concurrency_;
    return 0;
  }

  int stop() override {
    BOOST_LOG_TRIVIAL(info) << "[SRT]\tstop: requesting worker shutdown";
    stopping_.store(true);
    cv_.notify_all();
    for (auto& t : workers_) {
      if (t.joinable()) {
        t.join();
      }
    }
    workers_.clear();
    if (curl_share_ != nullptr) {
      curl_share_cleanup(curl_share_);
      curl_share_ = nullptr;
    }
    return 0;
  }

  int call_end(Call_Data_t call_info) override {
    Job job;
    job.shortName = call_info.short_name;
    job.talkgroupNum = call_info.talkgroup;
    job.startTime = call_info.start_time;
    job.audioType = call_info.audio_type;
    job.attempt = 0;
    job.nextAttemptAtMs = 0;

    // Same path OpenMHz uses for upload: the m4a from `create_base_filename` (enable `compress_wav` so it exists on disk).
    job.audioPath = call_info.converted;
    job.callMediaDir = call_media_directory_from(call_info);

    if (job.shortName.empty() || job.audioPath.empty() || job.startTime <= 0) {
      BOOST_LOG_TRIVIAL(warning) << "[SRT]\tcall_end: skip (incomplete) short=" << job.shortName << " path=" << (job.audioPath.empty() ? "empty" : "ok")
                                 << " start=" << job.startTime;
      return 0;
    }

    // Drop calls older than 24 hours (transcription backlog control)
    const std::time_t now = std::time(nullptr);
    if (now > 0 && (now - job.startTime) > (24 * 3600)) {
      BOOST_LOG_TRIVIAL(info) << "[SRT]\tcall_end: skip (call >24h old) short=" << job.shortName << " start=" << job.startTime;
      return 0;
    }

    const std::string log_base = file_basename(job.audioPath);
    const std::string log_full = job.audioPath;
    const std::string log_short = job.shortName;
    const long log_tg = job.talkgroupNum;
    const long log_st = job.startTime;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (queue_max_ > 0 && static_cast<int>(queue_.size()) >= queue_max_) {
        // Drop oldest job to prioritize most recent calls.
        auto it_oldest = queue_.begin();
        for (auto it = queue_.begin(); it != queue_.end(); ++it) {
          if ((it->startTime < it_oldest->startTime) || ((it->startTime == it_oldest->startTime) && (it->nextAttemptAtMs < it_oldest->nextAttemptAtMs))) {
            it_oldest = it;
          }
        }
        queue_.erase(it_oldest);
      }
      queue_.insert(std::move(job));
      BOOST_LOG_TRIVIAL(info) << "[SRT]\tcall_end: enqueued " << log_base << " full_path=" << log_full << " short=" << log_short
                              << " tg=" << log_tg << " start=" << log_st << " queue~=" << queue_.size();
    }
    cv_.notify_all();
    return 0;
  }

private:
  static std::int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
  }

  /**
   * Non-absolute `call_info.converted` paths are joined with the call’s media directory
   * (parent of `converted` from the same `Call_Data_t`, matching Trunk’s capture folder for that call).
   */
  static std::string resolve_audio_path(const std::string& raw, const std::string& call_media_dir) {
    if (raw.empty()) {
      return raw;
    }
    namespace fs = std::filesystem;
    const fs::path p(raw);
    if (p.is_absolute() || call_media_dir.empty()) {
      return p.lexically_normal().string();
    }
    return (fs::path(call_media_dir) / p).lexically_normal().string();
  }

  /**
   * Requeue after a recoverable failure (HTTP 429, 5xx, libcurl transport error, etc.).
   * Exponential backoff uses `retry_base_seconds` and `job.attempt` (before increment, matching prior 429 logic).
   * `k_max_backoff_delay_sec` allows ~15m waits for flaky WiFi / multi-minute ISP drops; honor Retry-After up to the same.
   */
  void requeue_with_network_backoff(Job job, int retry_base_seconds, const char* reason) {
    if (job.attempt >= retry_max_) {
      BOOST_LOG_TRIVIAL(error) << "[SRT]\trequeue: max attempts (" << retry_max_ << ") reached; reason=" << (reason ? reason : "?")
                                << " short=" << job.shortName << " path=" << file_basename(job.audioPath);
      return;
    }
    static constexpr int k_max_backoff_delay_sec = 900;
    static constexpr int k_max_retry_base_sec = 900;

    std::uniform_real_distribution<double> jitter_dist(0.0, 0.25);
    double jitter = 0.0;
    {
      std::lock_guard<std::mutex> rk(rng_mu_);
      jitter = jitter_dist(rng_);
    }
    const int base = std::max(1, std::min(k_max_retry_base_sec, retry_base_seconds));
    const int shift = std::min(job.attempt, 7);
    const int product = base * (1 << shift);
    const int exp = std::min(k_max_backoff_delay_sec, product);
    const int delay = static_cast<int>(exp * (1.0 + jitter));

    job.attempt = job.attempt + 1;
    job.nextAttemptAtMs = now_ms() + static_cast<std::int64_t>(delay) * 1000;
    const std::string log_short = job.shortName;
    const int log_attempt = job.attempt;

    {
      std::lock_guard<std::mutex> lk(mu_);
      if (queue_max_ > 0 && static_cast<int>(queue_.size()) >= queue_max_) {
        auto it_oldest = queue_.begin();
        for (auto it = queue_.begin(); it != queue_.end(); ++it) {
          if ((it->startTime < it_oldest->startTime) ||
              ((it->startTime == it_oldest->startTime) && (it->nextAttemptAtMs < it_oldest->nextAttemptAtMs))) {
            it_oldest = it;
          }
        }
        queue_.erase(it_oldest);
      }
      queue_.insert(std::move(job));
    }
    cv_.notify_all();
    BOOST_LOG_TRIVIAL(warning) << "[SRT]\trequeue: backoff reason=" << (reason ? reason : "?")
                               << " delay_s=" << delay << " next_attempt=" << log_attempt << " short=" << log_short;
  }

  void run_worker(int worker_id) {
    BOOST_LOG_TRIVIAL(info) << "[SRT]\trun_worker: started id=" << worker_id
                            << "; libcurl on this thread only; multi/select matches openmhz_uploader; queue lock not held during HTTP";
    while (!stopping_.load()) {
      Job job;
      {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [&]() { return stopping_.load() || !queue_.empty(); });
        if (stopping_.load()) break;

        // Pick the newest job that is ready to run (backoff elapsed), scanning from newest to oldest.
        const std::int64_t now = now_ms();
        auto it = queue_.end();
        for (auto rit = queue_.rbegin(); rit != queue_.rend(); ++rit) {
          if (rit->nextAttemptAtMs <= now) {
            it = std::prev(rit.base());
            break;
          }
        }

        if (it == queue_.end()) {
          // Nothing ready yet; wake up soon.
          cv_.wait_for(lk, std::chrono::milliseconds(200));
          continue;
        }

        job = *it;
        queue_.erase(it);
      }

      try {
        BOOST_LOG_TRIVIAL(info) << "[SRT]\tprocess_job: start short=" << job.shortName << " tg=" << job.talkgroupNum << " start=" << job.startTime
                                << " attempt=" << job.attempt << " file=" << file_basename(job.audioPath);
        process_job(std::move(job));
      } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(error) << "[SRT]\tprocess_job: exception " << e.what() << " short=" << job.shortName;
      }
    }
    BOOST_LOG_TRIVIAL(info) << "[SRT]\trun_worker: exiting";
  }

  void process_job(Job job) {
    if (openai_api_key_.empty() || trunk_server_base_url_.empty() || trunk_server_api_key_.empty()) {
      BOOST_LOG_TRIVIAL(warning) << "[SRT]\tprocess_job: skip (missing openai_api_key, trunk_server_base_url, or trunk_server_api_key) short=" << job.shortName;
      return;
    }

    // Re-check age at processing time
    const std::time_t now_sec = std::time(nullptr);
    if (now_sec > 0 && (now_sec - job.startTime) > (24 * 3600)) {
      BOOST_LOG_TRIVIAL(info) << "[SRT]\tprocess_job: skip (call >24h at run time) short=" << job.shortName << " start=" << job.startTime;
      return;
    }

    std::string srt;
    if (!job.srt_cache.empty()) {
      srt = std::move(job.srt_cache);
      BOOST_LOG_TRIVIAL(info) << "[SRT]\tprocess_job: retry upload only (cached SRT) short=" << job.shortName << " srt_bytes=" << srt.size();
    } else {
      const std::string audio_resolved = resolve_audio_path(job.audioPath, job.callMediaDir);
      if (audio_resolved.empty()) {
        BOOST_LOG_TRIVIAL(error) << "[SRT]\tprocess_job: resolved audio path is empty (raw converted=" << job.audioPath
                                 << " media_dir=" << job.callMediaDir << ") short=" << job.shortName;
        return;
      }
      BOOST_LOG_TRIVIAL(info) << "[SRT]\tprocess_job: audio_path=" << audio_resolved
                              << (job.audioPath != audio_resolved ? std::string(" (from raw=") + job.audioPath + ")" : std::string());
      if (!is_readable_non_empty_file(audio_resolved)) {
        BOOST_LOG_TRIVIAL(error) << "[SRT]\tprocess_job: audio file missing, not a regular file, or empty: " << audio_resolved
                                   << " short=" << job.shortName;
        return;
      }

      int retryAfterSeconds = 0;
      const bool transcribed = whisper_transcribe(audio_resolved, job.startTime, srt, retryAfterSeconds);
      if (!transcribed) {
        if (retryAfterSeconds > 0 && job.attempt < retry_max_) {
          requeue_with_network_backoff(std::move(job), retryAfterSeconds, "transcribe");
        } else {
          BOOST_LOG_TRIVIAL(error) << "[SRT]\tprocess_job: transcribe failed; not requeued (no backoff hint or max attempts) short=" << job.shortName
                                   << " attempt=" << job.attempt << " retryAfterSec=" << retryAfterSeconds
                                   << " max_attempts=" << retry_max_ << " path=" << audio_resolved;
        }
        return;
      }
    }

    if (srt.empty() || !srt_body_ok(srt)) {
      BOOST_LOG_TRIVIAL(warning) << "[SRT]\tprocess_job: no valid SRT for upload_subtitle short=" << job.shortName;
      return;
    }

    bool upload_transient = false;
    const bool posted = upload_subtitle(job, srt, upload_transient);
    if (posted) {
      BOOST_LOG_TRIVIAL(info) << "[SRT]\tprocess_job: upload_subtitle ok short=" << job.shortName << " tg=" << job.talkgroupNum
                              << " start=" << job.startTime;
      return;
    }
    if (upload_transient && job.attempt < retry_max_) {
      job.srt_cache = std::move(srt);
      requeue_with_network_backoff(std::move(job), 8, "upload_subtitle");
      return;
    }
    BOOST_LOG_TRIVIAL(error) << "[SRT]\tprocess_job: upload_subtitle failed (non-retryable or max attempts) short=" << job.shortName
                             << " attempt=" << job.attempt;
  }

  bool whisper_transcribe(
      const std::string& audioPath,
      long startTime,
      std::string& outSrt,
      int& outRetryAfterSeconds) {
    outSrt.clear();
    outRetryAfterSeconds = 0;

    const std::string url = openai_base_url_ + "/audio/transcriptions";

    CURL* curl = curl_easy_init();
    curl_mime* mime = nullptr;
    struct curl_slist* headerlist = nullptr;
    CURLM* multi_handle = curl_multi_init();
    if (curl == nullptr || multi_handle == nullptr) {
      if (multi_handle) {
        curl_multi_cleanup(multi_handle);
      }
      if (curl) {
        curl_easy_cleanup(curl);
      }
      BOOST_LOG_TRIVIAL(error) << "[SRT]\twhisper_transcribe: curl init failed path=" << audioPath;
      return false;
    }

    mime = curl_mime_init(curl);
    if (mime == nullptr) {
      curl_multi_cleanup(multi_handle);
      curl_easy_cleanup(curl);
      BOOST_LOG_TRIVIAL(error) << "[SRT]\twhisper_transcribe: curl_mime_init failed path=" << audioPath;
      return false;
    }
    curl_mimepart* part = curl_mime_addpart(mime);
    curl_mime_name(part, "model");
    curl_mime_data(part, openai_model_.c_str(), CURL_ZERO_TERMINATED);
    part = curl_mime_addpart(mime);
    curl_mime_name(part, "response_format");
    curl_mime_data(part, "srt", CURL_ZERO_TERMINATED);
    if (!openai_language_.empty()) {
      part = curl_mime_addpart(mime);
      curl_mime_name(part, "language");
      curl_mime_data(part, openai_language_.c_str(), CURL_ZERO_TERMINATED);
    }
    part = curl_mime_addpart(mime);
    curl_mime_name(part, "file");
    curl_mime_filedata(part, audioPath.c_str());
    curl_mime_type(part, "audio/mp4");
    part = curl_mime_addpart(mime);
    curl_mime_name(part, "start_time");
    curl_mime_data(part, std::to_string(startTime).c_str(), CURL_ZERO_TERMINATED);

    std::string response_buffer;
    std::string response_headers;

    headerlist = curl_slist_append(nullptr, "Expect:");
    {
      const std::string auth = "Authorization: Bearer " + openai_api_key_;
      headerlist = curl_slist_append(headerlist, auth.c_str());
    }

    {
      curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
      curl_easy_setopt(curl, CURLOPT_USERAGENT, "TrunkRecorder1.0");
      curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headerlist);
      curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);
      curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_to_string);
      curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response_buffer);
      curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, write_header_to_string);
      curl_easy_setopt(curl, CURLOPT_HEADERDATA, &response_headers);
      if (curl_share_ != nullptr) {
        curl_easy_setopt(curl, CURLOPT_SHARE, curl_share_);
        curl_easy_setopt(curl, CURLOPT_DNS_CACHE_TIMEOUT, curl_dns_ttl_);
      }
      curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
      curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 15000L);
      curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 120000L);

      BOOST_LOG_TRIVIAL(info) << "[SRT]\twhisper_transcribe: libcurl I/O wait starting (up to 120s for Whisper/HTTP, not the SRT job mutex) path=" << audioPath;
      curl_multi_add_handle(multi_handle, curl);
      srt_curl_run_multi(multi_handle);
      BOOST_LOG_TRIVIAL(info) << "[SRT]\twhisper_transcribe: libcurl I/O wait finished path=" << audioPath;

      long http_code = 0;
      curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
      CURLcode easy_result = CURLE_OK;
      {
        int msgs_left = 0;
        CURLMsg* msg = nullptr;
        while ((msg = curl_multi_info_read(multi_handle, &msgs_left)) != nullptr) {
          if (msg->msg == CURLMSG_DONE && msg->easy_handle == curl) {
            easy_result = msg->data.result;
            break;
          }
        }
      }

      curl_multi_remove_handle(multi_handle, curl);
      curl_multi_cleanup(multi_handle);
      multi_handle = nullptr;
      curl_easy_cleanup(curl);
      curl = nullptr;
      curl_mime_free(mime);
      mime = nullptr;
      curl_slist_free_all(headerlist);
      headerlist = nullptr;

      if (easy_result != CURLE_OK) {
        if (is_transient_curl_error(easy_result)) {
          outRetryAfterSeconds = 8;
        }
        BOOST_LOG_TRIVIAL(error) << "[SRT]\twhisper_transcribe: curl result " << static_cast<int>(easy_result) << " " << curl_easy_strerror(easy_result) << " path=" << audioPath
                                  << (outRetryAfterSeconds > 0 ? " (transient; will requeue with backoff)" : "");
        return false;
      }
      if (http_code == 429) {
        const int ra = parse_retry_after_seconds(response_headers);
        outRetryAfterSeconds = ra > 0 ? ra : 2;
        BOOST_LOG_TRIVIAL(warning) << "[SRT]\twhisper_transcribe: HTTP 429 retry_after=" << outRetryAfterSeconds << "s path=" << audioPath;
        return false;
      }
      if (!is_http_success(http_code)) {
        if (is_transient_http_status(http_code)) {
          outRetryAfterSeconds = 8;
        }
        BOOST_LOG_TRIVIAL(error) << "[SRT]\twhisper_transcribe: HTTP " << http_code << " path=" << audioPath
                                 << " body_prefix=" << response_buffer.substr(0, std::min(response_buffer.size(), size_t(200)))
                                 << (outRetryAfterSeconds > 0 ? " (transient; will requeue with backoff)" : "");
        return false;
      }
    }

    const std::string& response = response_buffer;

    {
      size_t p = 0;
      while (p < response.size() && (response[p] == ' ' || response[p] == '\t' || response[p] == '\n' || response[p] == '\r')) {
        p++;
      }
      if (p < response.size() && response[p] == '{') {
        try {
          const json j = json::parse(response);
          if (j.is_object() && j.contains("error") && j["error"].is_object()) {
            std::string msg = "unknown";
            const auto& e = j["error"];
            if (e.contains("message") && e["message"].is_string()) {
              msg = e["message"].get<std::string>();
            }
            BOOST_LOG_TRIVIAL(error) << "[SRT]\twhisper_transcribe: API error: " << msg << " path=" << audioPath;
            return false;
          }
        } catch (const std::exception&) {
          // Not JSON; body may be SRT (unlikely to parse as {…} in practice).
        }
      }
    }

    std::string srt = response;
    strip_utf8_bom(srt);
    if (!srt_body_ok(srt)) {
      outRetryAfterSeconds = 5;
      BOOST_LOG_TRIVIAL(error) << "[SRT]\twhisper_transcribe: expected SRT with cues (not WebVTT); will requeue if attempts remain; body_prefix="
                               << response.substr(0, std::min(response.size(), size_t(200))) << " path=" << audioPath;
      return false;
    }

    outSrt = std::move(srt);
    BOOST_LOG_TRIVIAL(info) << "[SRT]\twhisper_transcribe: ok path=" << audioPath << " start_time=" << startTime << " srt_bytes=" << outSrt.size();
    return true;
  }

  /** `POST /:shortName/upload_subtitle` — JSON body includes `srt` (SubRip from `response_format=srt`). */
  bool upload_subtitle(const Job& job, const std::string& srt, bool& out_transient) {
    out_transient = false;
    // Match the existing call audio objectKey convention from trunk-server uploads:
    // media/<shortName>/<talkgroupNum>/<shortName>-<talkgroupNum>-<start_time>.m4a
    const std::string objectKey =
        "media/" + job.shortName + "/" + std::to_string(job.talkgroupNum) + "/" + job.shortName + "-" +
        std::to_string(job.talkgroupNum) + "-" + std::to_string(job.startTime) + ".m4a";

    const std::string upload_url = trunk_server_base_url_ + "/" + job.shortName + "/upload_subtitle";
    json payload;
    payload["api_key"] = trunk_server_api_key_;
    payload["objectKey"] = objectKey;
    payload["srt"] = srt;
    const std::string body = payload.dump();

    CURL* curl = curl_easy_init();
    struct curl_slist* headerlist = nullptr;
    CURLM* multi_handle = curl_multi_init();
    if (curl == nullptr || multi_handle == nullptr) {
      if (multi_handle) {
        curl_multi_cleanup(multi_handle);
      }
      if (curl) {
        curl_easy_cleanup(curl);
      }
      BOOST_LOG_TRIVIAL(error) << "[SRT]\tupload_subtitle: curl init failed short=" << job.shortName;
      return false;
    }

    std::string response_buffer;
    headerlist = curl_slist_append(nullptr, "Expect:");
    headerlist = curl_slist_append(headerlist, "Content-Type: application/json");

    curl_easy_setopt(curl, CURLOPT_URL, upload_url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "TrunkRecorder1.0");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headerlist);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_to_string);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response_buffer);
    if (curl_share_ != nullptr) {
      curl_easy_setopt(curl, CURLOPT_SHARE, curl_share_);
      curl_easy_setopt(curl, CURLOPT_DNS_CACHE_TIMEOUT, curl_dns_ttl_);
    }
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 15000L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 30000L);

    BOOST_LOG_TRIVIAL(info) << "[SRT]\tupload_subtitle: libcurl I/O wait starting (up to 30s for trunk-server, not the SRT job mutex) short=" << job.shortName;
    curl_multi_add_handle(multi_handle, curl);
    srt_curl_run_multi(multi_handle);
    BOOST_LOG_TRIVIAL(info) << "[SRT]\tupload_subtitle: libcurl I/O wait finished short=" << job.shortName;

    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    CURLcode easy_result = CURLE_OK;
    {
      int msgs_left = 0;
      CURLMsg* msg = nullptr;
      while ((msg = curl_multi_info_read(multi_handle, &msgs_left)) != nullptr) {
        if (msg->msg == CURLMSG_DONE && msg->easy_handle == curl) {
          easy_result = msg->data.result;
          break;
        }
      }
    }

    curl_multi_remove_handle(multi_handle, curl);
    curl_multi_cleanup(multi_handle);
    curl_easy_cleanup(curl);
    curl_slist_free_all(headerlist);

    if (easy_result != CURLE_OK) {
      out_transient = is_transient_curl_error(easy_result);
      BOOST_LOG_TRIVIAL(error) << "[SRT]\tupload_subtitle: curl " << static_cast<int>(easy_result) << " " << curl_easy_strerror(easy_result) << " short=" << job.shortName
                              << (out_transient ? " (transient)" : "");
      return false;
    }
    if (!is_http_success(http_code)) {
      out_transient = is_transient_http_status(http_code);
      BOOST_LOG_TRIVIAL(error) << "[SRT]\tupload_subtitle: HTTP " << http_code << " " << response_buffer
                               << (out_transient ? " (transient; will requeue with backoff if attempts remain)" : "");
      return false;
    }
    return true;
  }

private:
  std::string openai_api_key_;
  std::string openai_base_url_;
  std::string openai_model_;
  /** ISO-639-1 for OpenAI `language` field; empty = omit (server uses WHISPER_LANGUAGE / autodetect). */
  std::string openai_language_;

  std::string trunk_server_base_url_;
  std::string trunk_server_api_key_;

  /** Shared DNS cache: same pattern as openmhz_uploader / rdioscanner (parse_config + lock callbacks). */
  CURLSH* curl_share_ = nullptr;
  long curl_dns_ttl_ = 300;

  int queue_max_ = 512;
  int retry_max_ = 16;
  /// Parallel `POST /audio/transcriptions` jobs (separate worker threads; use >1 to fill a self-hosted queue).
  int transcribe_concurrency_ = 12;

  std::atomic<bool> stopping_{false};
  std::mutex mu_;
  std::condition_variable cv_;
  struct JobLess {
    bool operator()(const Job& a, const Job& b) const {
      if (a.startTime != b.startTime) return a.startTime < b.startTime;
      if (a.nextAttemptAtMs != b.nextAttemptAtMs) return a.nextAttemptAtMs < b.nextAttemptAtMs;
      if (a.talkgroupNum != b.talkgroupNum) return a.talkgroupNum < b.talkgroupNum;
      return a.audioPath < b.audioPath;
    }
  };
  std::multiset<Job, JobLess> queue_;
  std::vector<std::thread> workers_;
  std::mutex rng_mu_;

  std::mt19937 rng_{std::random_device{}()};
};

static boost::shared_ptr<Srt_Plugin> create() { return boost::shared_ptr<Srt_Plugin>(new Srt_Plugin()); }

BOOST_DLL_ALIAS(create, create_plugin)

