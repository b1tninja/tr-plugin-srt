# tr-plugin-srt

Native [Trunk Recorder](https://github.com/Trunk-Recorder) plugin: queue finished calls, transcribe with **`response_format=srt`**, and upload **SubRip** subtitles to **trunk-server** (`POST /:shortName/upload_subtitle` with JSON field **`srt`**). Logs are prefixed with **`[SRT]`**.

## Layout

- **`srt_plugin/`** — plugin sources (`srt_plugin.cc`, `CMakeLists.txt`); same idea as an `example_plugin/` layout in a Trunk plugin example.
- **`config.json`** — example `plugins` entry (copy fields into your Trunk config).
- **`PKGBUILD`** — optional [Arch Linux](https://wiki.archlinux.org/title/PKGBUILD) package from a clean `makepkg` run.

## Requirements

- A **trunk-recorder** checkout: sibling path **`../trunk-recorder`** is the default for CMake (`TRUNK_RECORDER_DIR`), or set it to your Trunk **repo root** (the directory that contains the `trunk-recorder` subfolder with headers).
- **Boost** (log, log_setup, thread, filesystem) and **libcurl** for the build.
- For self-hosted **Whisper**, use a separate stack such as **[local-whisper-service](https://github.com/jcapella/local-whisper-service)** (clone it next to this repo and point **`openai_base_url`** at it). Tuning, queue sizing, and compose notes live in that project’s README.

## Config

See **`config.json`**. Merge the plugin object into your Trunk Recorder config.

| Field | Notes |
|--------|--------|
| **`name`** | Display name (example: `SRT (Whisper)`). |
| **`library`** | Trunk loads this module: **`libtr_plugin_srt.so`** (Linux) or **`tr_plugin_srt.dll`** (Windows). |
| **`openai_api_key`** | Your transcription API key (or the key your self-hosted service expects). |
| **`trunk_server_base_url`**, **`trunk_server_api_key`** | trunk-server URL and the system upload key for the short name. |
| **`queue_max`**, **`transcribe_concurrency`**, **`retry_max`**, etc. | See the longer notes in the config section below. |

**Required (plugin):** `openai_api_key`, `trunk_server_base_url`, `trunk_server_api_key`, plus valid **`name`** and **`library`**.

**Optional:** `openai_base_url` (default `https://api.openai.com/v1`), `openai_model`, `openai_language` (`""` to omit the field and follow the server’s `WHISPER_*`), `queue_max` (default `512`), `transcribe_concurrency` (default `12` in code, sample config often `32` for self-hosted), `retry_max` (default `16`).

**Operator checklist (self-hosted Whisper):** use **one** local-whisper container per GPU; set **`transcribe_concurrency`** in the same ballpark as **`WHISPER_FFMPEG_PROCESSES`** and **above** **`WHISPER_MICRO_BATCH_MAX`**; give Docker/WSL enough CPU/RAM and **`shm_size`**. When tuning, use **local-whisper-service**’s `GET /health` and the capacity sections in that README (do not run two full models on the same GPU without a plan). Align **`queue_max`** with the plugin’s `queue_max` when the *plugin* work queue is the limit.

**More detail:** OpenAI’s transcription API ( **`response_format=srt`** ) is described in the [OpenAI speech-to-text](https://developers.openai.com/api/docs/guides/speech-to-text) guide. Log lines to watch: **`[SRT] requeue: max attempts reached`** (raise **`retry_max`** only for long multi-hour outage patterns).

## How it works

- Hooks `Plugin_Api::call_end(Call_Data_t call_info)`.
- Upload path matches OpenMHz: **`call_info.converted`** (`.m4a` from `create_base_filename`). Enable **`compress_wav`** in Trunk so that file exists; otherwise the pre-check skips the job.
- The path is checked on disk: missing, not a regular file, or empty → skip with a log line that includes the **full** path.
- If **`converted`** is not absolute, it is resolved using the call’s media directory.
- `CURLE_GOT_NOTHING` (52) from libcurl after the file check usually means the **transcription HTTP service** did not return a body (down service, wrong URL, firewall, etc.), not a missing file.
- Transcription: `POST …/audio/transcriptions` with **`response_format=srt`**. The same SRT is sent to trunk’s **`upload_subtitle`** with JSON **`srt`**.

## Build

CMake **target** is **`srt_plugin`**; **output name** is **`tr_plugin_srt`** (so the built file is `libtr_plugin_srt.so` or `tr_plugin_srt.dll` under **`build/srt_plugin/`** for Release on Windows).

```bash
git clone <your-fork-or-upstream> tr-plugin-srt
cd tr-plugin-srt
cmake -S . -B build -DTRUNK_RECORDER_DIR="../trunk-recorder"
cmake --build build --config Release
```

Copy/install the module to Trunk’s plugin library directory (e.g. `/usr/lib/trunk-recorder/` on Linux) and set **`library`** in the plugin entry to the basename above.

**Arch Linux:** from the repo root, `makepkg -f` uses **`PKGBUILD`** (no bundled tarball `source=`; the prepare step copies the tree). Install dependencies per **`makedepends`** in the PKGBUILD (this includes **GNU Radio** so your environment matches a typical **trunk-recorder** build when **`TRUNK_RECORDER_DIR`** points at that tree).

## License

[MIT](LICENSE)
