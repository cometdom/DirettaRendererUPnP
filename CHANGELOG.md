# Changelog

## [2.5.32] - 2026-12-30

### Fixed
- **`RingAccessGuard`/`beginReconfigure()` handshake could let an audio read and a ring resize/clear run concurrently** (issue #103/PR #104, carlosqwqqwq). Both sides announce intent by writing their own atomic and then reading the other's (`RingAccessGuard`'s `users_.fetch_add()` then re-checking `reconfiguring`; `beginReconfigure()`'s `m_reconfiguring.store(true)` then spinning on `m_ringUsers`) — a Dekker-style pattern that `acquire`/`release` alone does not protect against StoreLoad reordering on x86-64 TSO, ARM64 or RISC-V: each side can observe the other's pre-write state and believe it has exclusive access at the same time. Fixed by raising both sides of the handshake to `memory_order_seq_cst` (the other three operations in the protocol — the fast-path early check, the bail-out decrement, and the destructor's decrement — don't carry the exclusion guarantee and are correctly left alone). Reproduced directly: an isolated extraction of the exact pattern showed 12–169 real violations per 2-second run under contention on real x86-64 hardware with the old orderings, zero across multiple runs with the fix; independently confirmed under ThreadSanitizer. `beginReconfigure()` runs on every format change (PCM↔DSD, rate change, pause/resume), not just rarely, so the window was realistically exercised in normal use, with a concurrent ring resize as the plausible consequence rather than just an occasional wrong sample. Verified: clean build, `make test` 37/0.

## [2.5.31] - 2026-12-09

### Fixed
- **Pause then Play skipped forward by the buffered audio.** `pausePlayback()` played the fade-out and then emptied the ring, and `resumePlayback()` emptied it again: everything buffered after the pause point was never played (the ring is kept between 30% and 70% full, so roughly 0.15–0.35 s for local playback, up to about 2 s for remote streams, more with a larger `--pcm-buffer-seconds`). The ring was emptied so that a late SDK callback could not replay music at full level after the shutdown silence. The pause now keeps the ring: once the 10 ms fade-out has gone out, `m_paused` is set before `stop()`, and `getNewStream()` holds silence without popping whenever `m_paused` is set, which covers that late-callback window. Resume keeps the ring, re-arms the prefill only if it no longer covers it, and fades back in. `flushForSeek()` now drops the ring when called while paused (it used to return early, harmless only because the pause had already emptied it), so a seek during a pause doesn't replay the old position. Same fix as slim2diretta v1.4.37 (reported there by Viking). Verified: clean build, `make test` unaffected (only the known flaky `test_memcpy_audio_fixed_timing_variance`). Not yet verified on hardware.

## [2.5.30] - 2026-12-05

### Fixed
- **CPU tuner isolating every core on SMT machines with adjacent sibling threads.** When `thread_siblings_list` of CPU 0 is written as a range (`0-1`), `calculate_cpu_allocation()` failed to exclude those threads, so `isolcpus` covered the whole machine (`isolcpus=0-15 irqaffinity=0-1` on 8 cores / 16 threads). Machines reporting `0,8`-style lists were not affected. Machines already tuned with the wrong list: run `sudo ./diretta-renderer-tuner.sh revert`, then `apply`, then reboot. Reported by Bertrand (renesenses). New check: `tests/tuner_cpu_allocation.sh`.

## [2.5.29] - 2026-11-29

### Fixed
- **`Stop` could wait up to ~28 seconds for a stalled next-track preload** (PR #101, kstirman — reported against an Audirvāna relay). `preloadNextTrack()`'s `decoder->open()` blocks on FFmpeg I/O with no way to interrupt it except its own stall timeout; `Stop` and a URI change had no way to cut that short. `AudioDecoder::open()` gained an optional cancellation token (`std::shared_ptr<const std::atomic<bool>>`), checked first in the FFmpeg interrupt callback; `Stop`/`setCurrentURI()` flip it via a `std::weak_ptr` the instant they run, aborting a blocked `open()` almost immediately instead of waiting out FFmpeg's own timeout. The preload thread itself moved from a raw `std::thread` + atomic-bool flag to a `std::shared_future` (`std::async`), so `Stop` and the EOF path can each independently wait for the same in-flight preload without racing to join the same `std::thread` object. A new `m_trackRevision` counter (protected by `m_mutex`) closes a related, previously-latent gap: after waiting for a preload across an unlocked window during EOF handling, `process()` now re-validates that the engine is still `PLAYING` and the track hasn't changed before using the result — the old code had no such re-check. New regression driver (`tests/preload_stop.cpp`/`.py`, `make test-preload-stop`): a loopback HTTP fixture that sends headers and withholds (or releases just before `Stop`) the body. Verified: reproduced the original hang on `main` directly (stalls past the test harness's own 3 s timeout, consistent with the reported ~28 s); the fix passes 12/12 on both the withheld-body stall scenario (`Stop` completing in 16-92 ms) and the body-released-just-before-`Stop` race scenario. Lock ordering (`m_mutex` → `m_preloadMutex`, never reversed) traced through every call site to rule out a new deadlock; `make test` 37/0. Not yet confirmed against a real Audirvāna relay — the author's own report and regression fixture are the closest available reproduction.

## [2.5.28] - 2026-11-23

### Fixed
- **End of the previous track cut off on a gapless format change** (sample rate, bit depth, channels or PCM↔DSD). The audio callback for the new track runs as soon as the previous one is fully decoded, while the ring still holds the previous track's tail; on a format change it called `stopPlayback(false)` straight away, which fades out and empties the ring. Up to 70% of the ring was lost (the decode thread keeps it between 30% and 70%): about 0.35 s for local playback, up to about 2 s for remote streams (3 s ring), about 1.4 s above 192 kHz, more with a larger `--pcm-buffer-seconds`. The callback now waits until about 10 ms are left before that stop (no underrun), bounded by the buffered time + 1 s and extended during a pause; a stop, a new URI or a shutdown interrupts the wait. Same root cause and fix as slim2diretta v1.4.34 (found there by masakik, confirmed on his hardware). Verified: clean build, `make test` unaffected (`test_memcpy_audio_fixed_timing_variance` occasionally fails on timing noise alone, with or without this change). Not yet verified on hardware with the renderer itself.

## [2.5.27] - 2026-11-21

### Fixed
- **Core dump on Diretta Host SDK 160, during shutdown/close** (reported by SwissMountainsBear/Pierre; SDK 158 unaffected). The crash trace showed the main thread asleep inside `DirettaSync::close()`'s post-disconnect delay — right after `DIRETTA::Sync::close()` — while the worker thread segfaulted concurrently inside the SDK's own `DIRETTA::Sync::syncWorker()`. Root cause: `close()` called `DIRETTA::Sync::close()` *before* `joinWorkerWithTimeout()`, leaving the worker thread's `while(m_running)` loop free to keep calling the base class's `syncWorker()` on another thread while the SDK object was torn down on the calling thread — the exact hazard `reopenForFormatChange()` already guards against a few lines below, with its own `// CRITICAL: Stop worker thread BEFORE closing SDK to prevent use-after-free` comment, just in the opposite (safe) order. SDK ≤158 apparently tolerated the race through its own internal timing; SDK 160 doesn't. Fixed by reordering `close()` to match `reopenForFormatChange()`'s already-correct pattern. **Confirmed fixed on real hardware by SwissMountainsBear/Pierre**, building against SDK 160.

## [2.5.26] - 2026-11-11

### Added
- **`varpriotime` transfer mode** (PR #100, Koala887/Daniel). A variable-cycle transfer mode specified by priority cycle frequency in Hz instead of target cycle time in µs: exposes `Sync::configTransferVarPrioTime(std::uint32_t)` / `ProfileMaker::configTransferVarPrioTime(std::uint32_t)`. New `--prio-time <Hz>` CLI flag and `PRIO_TIME` config key (default 300 Hz), wired through both the direct-`Sync` and `TargetProfile` code paths, both systemd launcher scripts, `install.sh`'s settings-migration list, and both WebUI profiles — the same plumbing as every other `--transfer-mode` option.

### Changed
- **Minimum supported Diretta Host SDK raised to 155.** `configTransferVarPrioTime()` only exists from SDK 155 onward (absent from 148/149/150), and the PR calls it without the SFINAE/`if constexpr` compatibility guard this project normally uses for version-conditional SDK calls — so a build against SDK 149/150 now fails outright, not just the new mode. Left unguarded deliberately: self-installers already track current SDK releases closely, and the AudioLinux/GentooPlayer package maintainers do too, so the maintenance cost of one more compatibility shim wasn't judged worth it for this one optional mode. Anyone still building against SDK 150 or earlier needs to download SDK 155+ first.

## [2.5.25] - 2026-11-08

### Fixed
- **Diretta Host SDK 157 source compatibility.** SDK 157 removed the `uint16_t ifno` (host interface number) parameter of `Sync::open()` — this renderer always passed 0 — and appended two optional custom-socket pointers (`ACQUA::EthernetSocket*`, default `nullptr`), so the build failed. New `SdkOpenWithoutIfno<S>` probe in `sdkOpen()` (same SFINAE/`if constexpr` pattern as the SDK 155 port), checked first, calls it without `ifno` and leaves the socket pointers at their defaults. The other header changes in 157 do not affect this codebase: the `Find` socket constructor now takes a pointer (only `Find(const Setting&)` is used here), and the new `Find::Setting::RequestMS` is initialised by the SDK's own `Setting()` constructor. Ported from slim2diretta v1.4.31 (same fix, reported there by Auke). Verified: clean build against SDK 157, 155, 150 and 149, no new warnings, Makefile auto-detects 157, `make test` 37 passed / 0 failed. The identical change was confirmed on hardware in slim2diretta v1.4.31 (Auke, SDK 157); not yet run on hardware with the renderer itself.

## [2.5.24] - 2026-10-24

### Fixed
- **`--dop` refused a sink that only accepted 32-bit PCM, even though DSD stayed playable there** (measured and proposed by hoorna/Alfred on a Diretta Target with `PCM24bit` disabled, behind a Lyngdorf TDAI-2170 whose own ALSA info reports `S32_LE` only). `open()` required the sink to accept exactly 24-bit for DoP; on a 32-bit-only sink it fell back and `open()` refused the track outright — forcing DSD to be converted to PCM upstream instead. `open()` now accepts 24 **or** 32-bit for DoP; `pushDSDToDoP()` gained a `wordBytes` parameter (3, unchanged default, or 4) — the 32-bit word keeps the same marker-byte-on-top layout, with the extra byte as a zero pad at the low end (the same MSB-aligned S24-in-S32 convention already used elsewhere in the ring). **Confirmed on real hardware** (hoorna/Alfred, GentooPlayer on a Pi 4 → Diretta Target → Lyngdorf over USB): DSD64 and DSD128, `PCM24bit` enabled and disabled, with and without `--dop-msb` — eight runs, zero underruns, zero errors; the DSD payload bytes were traced byte-for-byte identical between the 24-bit and 32-bit paths (only the zero pad differs), and the DAC's own front-panel display confirmed correct DSD lock in every 32-bit case. The 24-bit path was diffed byte-for-byte against the pre-change baseline and is untouched.
- **Shutdown deadlock in `UPnPDevice::stop()`** (reported and root-caused by hoorna/Alfred, with full log traces pinpointing the exact race). `stop()` held `m_stateMutex` across `UpnpSendAdvertisement()`/`UpnpUnRegisterRootDevice()`/`UpnpFinish()` — and `UpnpFinish()` blocks until libupnp's own worker threads finish, while every SOAP action handler (`actionGetTransportInfo()` etc.) takes that same mutex as its first statement. A control point polling during shutdown — `GetTransportInfo` every few seconds is routine for Roon, LMS, BubbleUPnP — could land a request in a libupnp worker thread right as `stop()` took the lock: permanent AB-BA deadlock, not a transient race, and the v2.5.13 per-thread signal blocking means a second Ctrl-C can't help either. Nothing short of `SIGKILL` got out of it. Fixed: `m_running` is now `std::atomic<bool>`; `stop()`'s lock now protects only the flag flip and picking up `m_deviceHandle`, with the libupnp calls (including `UpnpFinish()`) running with no lock held at all; `handleActionRequest()` checks the atomic flag before ever touching `m_stateMutex`. **Confirmed on real hardware** (hoorna/Alfred): a script hammering `GetTransportInfo` as fast as responses allow, five rounds per build — the pre-fix binary hung all 5 of 5 rounds (confirmed via `eu-stack`: main thread stuck in `UpnpFinish()`, three worker threads stuck on the same mutex, matching three logged actions with no "Stopped" after them); the fixed binary completed cleanly all 5 of 5 rounds, 214–215 ms each, with 2–4 requests landing inside the shutdown window on every single round (16 across the five) — so the fix passes despite the race being hit every time, not for lack of opportunity. Also identified: the control point polling every 5 seconds that made this a routine occurrence in the field, not just a stress-test artifact, is slim2UPnP's own `startWatchdog(5)`.
- **Three follow-ups found during hoorna/Alfred's hardware confirmation of the two fixes above.** (1) The `[DoP POP]` verbose diagnostic decoded a hardcoded 6-byte stereo frame regardless of the actual word width, producing nonsense lines for the new 32-bit path (the raw hex above those lines was always correct — this was a display-only bug). Now walks `wordBytes`/channels generically. (2) `test_pushDSD_dop_encoding` and `test_pushDSD_dop_msb_encoding` — the two "pre-existing, unrelated" failures this project has carried since the DoP byte order changed at v2.5.8 — turned out to be exactly that: left behind at that change, expecting the old `[DSD_N, DSD_N+1, marker]` order instead of the current, hardware-confirmed `[DSD_N+1, DSD_N, marker]`. Both corrected; `make test` is clean for the first time in a long while (37 passed, 0 failed). (3) Two small thread-safety follow-ups to the `stop()` fix: `handleActionRequest()`'s early return now sets `ErrCode` 501 ("Action Failed") so a request arriving after shutdown starts gets a proper SOAP fault instead of a bare, bodyless HTTP 500 (measured by hoorna/Alfred); `sendAVTransportEvent()`, `sendRenderingControlEvent()` and `handleSubscriptionRequest()` all used to re-read `m_deviceHandle` after releasing `m_stateMutex` for their `UpnpNotify()`/`UpnpAcceptSubscription()` call — safe before this release (the handle never changed concurrently), but a latent race now that `stop()` no longer holds the lock across teardown. All three now capture the handle once, under the lock, and use that local copy throughout.

## [2.5.23] - 2026-10-07

### Fixed
- **SDK 155 source compatibility** — four breaking API changes in the Diretta Host SDK's revision 155, three anticipated ahead of this port and a fourth found only by actually compiling against a real SDK 155 tree. All four resolved at compile time via SFINAE/`if constexpr` (the same pattern already used for `sdkConnect()`/`sdkMsMode()`), so `DirettaSync.cpp` builds unmodified against SDK 149, 150 and 155 — no version pinning needed: (1) `Sync::open()` gained a trailing `bool diswork` parameter, no default; (2) `Sync::Info::supportMSmode` (a bitmask field on SDK ≤150) became three separate boolean methods (`checkSinkSupportMSmode1()`/`2()`/`3()`); (3) `Find::Setting::Name` was removed outright with no replacement — purely cosmetic (3 of 4 construction sites in this codebase never set it anyway). Verified: clean build against SDK 149, 150 and 155, `make test` unaffected (32 passed/2 failed, same pre-existing unrelated DoP-encoding failures as before), `--list-targets` exercises the `Find::Setting`/discovery path cleanly against SDK 155. See `docs/CLAUDE.md`'s "SDK 155 breaking API changes" section for the full per-item writeup.

## [2.5.22] - 2026-10-07

### Fixed
- **`TARGET_SPEED` (forced link speed on the target NIC) lost after reboot** (Auke, Raspberry Pi 5 / Fedora 44, `TARGET_SPEED=10`). `start-renderer.sh` ran `ethtool -s` once, as soon as `network-online.target` was reached — which can happen through the control NIC alone, before the target NIC is ready: the launcher logged `failed to set speed/duplex` and the link stayed at 1000 Mbit/s (users worked around it with an unbounded `ExecStartPre` wait loop). The launcher now waits for the interface (≤30 s) and its carrier (≤10 s, then 2 s for NetworkManager/networkd to settle), applies the setting, reads the negotiated speed back and retries once on mismatch — logging `Link speed on <iface>: 10Mbit/s (OK)`, or a warning. Bounded (~45 s worst case, e.g. target powered off) and never fatal. Confirmed on Pi 5 by Auke. Any `ExecStartPre` override added as a workaround can be removed (`sudo systemctl revert diretta-renderer`).
- `diretta-renderer.conf` template: documents the 10 Mbps ceiling (PCM 96 kHz / DSD64).

## [2.5.21] - 2026-09-30

### Fixed
- **WebUI: `_send_redirect()` could 500 on a non-ASCII flash message, and Restart/Stop never worked on OpenRC** (issue #99, harmonyosnews — found while packaging for GentooPlayer). Two independent bugs, both hit by any WebUI action that changes settings: (1) `http.server` encodes response headers as latin-1, so a localized message or an accented `systemctl`/`rc-service` stderr line raised `UnicodeEncodeError`, turning the 303 redirect into a 500 (the settings page appeared to do nothing) — `_send_redirect()` now percent-encodes the `Location` header via `urllib.parse.quote()`, keeping `/?&=` unescaped so the query string stays intact; (2) `restart_service()`/`stop_service()` were hardcoded to `systemctl`, so the Restart/Stop buttons silently did nothing on GentooPlayer/Gentoo/Alpine (OpenRC, PID 1 = `init`) — the resulting `FileNotFoundError` was even reported back as a misleading "systemctl not found". Ported slim2UPnP's already-proven `shutil.which()`-based systemd/OpenRC detection (slim2UPnP's copy of this shared file had already fixed bug 2 independently, but not bug 1). Same two fixes ported to slim2Diretta (v1.4.26) and the header fix to slim2UPnP (v0.1.35-beta), since all three share this file.

## [2.5.20] - 2026-09-22

### Fixed
- **Clicks when PCM playback is cut or restarted in the middle of the music** (herisson-88; first reported on Audiophile Style by an Audirvana user — clicks on Stop and on track skip —, reproduced and confirmed fixed by listening with Audirvana on a Holo Audio Red). `getNewStream()` went from a music buffer straight to a zero buffer, and back: a step in the waveform, heard as a short click whose level depends on the sample value where the cut lands — hence "regularly", not always. Audirvana makes it easy to hear because it skips tracks with `Stop` → `SetAVTransportURI` → `Play` (25 ms apart, captured on the wire), so every skip goes through `onStop` → `stopPlayback(false)`. New `PcmFade.h`: 10 ms smoothstep ramps, exact Q16 integer gain (monotonic at every rate), samples rounded to nearest, no allocation or I/O in the callback thread.
  - **Fade-out** before the shutdown silence (Stop, Pause, track skip, format change, close — whenever the worker is still playing): `requestShutdownSilence()` asks for it, `getNewStream()` keeps popping the ring through the ramp and only then sends the silence buffers. Stop/Pause take 10 ms longer.
  - **The ring is dropped behind the shutdown silence** (`playOutShutdownSilence()`, shared by Stop, Pause, close and the DSD quick resume): it used to stay full of music, which the worker would pop again, at full level, on any callback arriving after the silence count had run out and before `stop()` took effect. It is now emptied as soon as the worker is on silence (prefill restarted, so only silence can follow). Nothing is lost: `open()` and `resumePlayback()` threw that content away anyway.
  - **Seek**: the old position is faded out before `flushForSeek()` drops the ring (it used to be cut dead; same `playOutShutdownSilence()` as a Stop; the call now blocks the decode thread ~15 ms, 60 ms at most), and the new position is faded in.
  - **Fade-in** on the first music buffers after a resume from pause and at the end of a rebuffering (underrun, post-reconnect) — the places where the music comes back mid-waveform. An underrun itself cannot be faded out: there is nothing left to fade.
  - **What stays bit-exact**: a track started by `Play` is not faded in (`open()` cancels the request) and gapless transitions are untouched — only a seek, a resume or a rebuffering is faded in, wherever it lands. In steady playback `getNewStream()` gains one atomic load (`m_fadeInRequest`, next to `m_prefillComplete`) and one test of a member owned by the callback thread, after the pop; nothing writes them while the music plays.
  - 16/24/32-bit PCM only: native DSD, DoP, and DoP pre-encoded by the media server (marker bytes detected on the first faded buffer) keep the previous behaviour, since none of them can be scaled. If nothing was playing (prefill, rebuffering) the fade-out is skipped and the silence starts as before; if the ring runs dry (natural end of track) the ramp stops there.
  - `kill -USR1` now reports `Fade-outs: N complete, M skipped; fade-ins: K`, so the ramps can be checked on a `NOLOG` build.
  - Not changed: the auto-stop path taken when `SetAVTransportURI` arrives during playback without a prior `Stop` (`stopPlayback(true)`, no silence at all) — Audirvana does not use it and it was not reproduced; `requestPostReconnectRebuffering()` still cuts to silence un-faded (the return is faded in); a `Seek` handled between `Play` and the first decode cycle starts mid-music without a fade-in, as before (`flushForSeek()` has nothing to flush yet and `open()` cancels the request) — seeking is refused while stopped, so the window is a few ms.

## [2.5.19] - 2026-09-09

### Fixed
- **`install.sh`'s `get_libdir()` sent Fedora aarch64 hosts to the wrong FFmpeg library directory, causing a false "FFmpeg version mismatch" build abort** (reported by simonhiggs on Fedora 44 aarch64/Raspberry Pi). Fedora/RHEL use `/usr/lib64` on every 64-bit architecture they ship — x86_64, aarch64, ppc64le — not just x86_64, but `get_libdir()` only routed to `/usr/lib64` when `uname -m = x86_64`, so on aarch64 the freshly-built FFmpeg installed to `/usr/lib` instead. `pkg-config` still only searches `/usr/lib64/pkgconfig` there, so it silently failed to find `libavformat.pc` — and the Makefile's `FFMPEG_LIB_VERSION` detection, which relied on a `||` between piped shell commands (an exit-status check on `cut`, not on whether `pkg-config` actually produced output), returned an empty string instead of falling back to `unknown`. The mismatch guard only special-cased the literal string `"unknown"`, not empty, so it treated "couldn't detect the library version at all" as a real version disagreement and aborted the build — even though the FFmpeg that had just been built and installed (confirmed working, all four DSD decoders present) was in fact correct. Fixed at both layers: `get_libdir()` now checks only for `/usr/lib64`'s existence (Debian/Ubuntu, which don't have a real `/usr/lib64` on any arch, are unaffected); the Makefile's detection explicitly tests for empty output instead of relying on pipe exit-status propagation, and the mismatch guard now also treats an empty version the same as `unknown` on both sides. `make FFMPEG_IGNORE_MISMATCH=1` remains available as an immediate workaround on affected installs pending this release.
- `sdkMsMode()` (v2.5.18) now logs `"n/a"` instead of `-1` when the SDK doesn't expose `is_MSmode()` — adopted from herisson-88's independent fix in PR #97 (closed as a duplicate of v2.5.18's fix); more readable in the log than a bare `-1` that could be misread as an actual mode value.

## [2.5.18] - 2026-09-09

### Fixed
- **Build broke against some SDK 149 installs: "use of undeclared identifier 'is_MSmode'"** (reported by Didier/ds21 on Fedora, building v2.5.17 fresh via `setup.sh`). `logNegotiatedProfile()` (new in v2.5.16/PR #94) calls `Sync::is_MSmode()` unconditionally to log the negotiated MS mode at each `OPEN`; that getter exists in the SDK 149 tree this project's own install/test machine happens to have, but not in the specific SDK 149 sub-revision `setup.sh` fetched for Didier — "SDK 149" isn't one fixed snapshot. Same class of problem `connect()` already had between SDK 149/150 (fixed in v2.5.16), just not covered by the same guard back then. Fixed identically: `SdkHasMSmode<S>`/`sdkMsMode()` resolve the call at compile time via SFINAE (`if constexpr`), logging `msMode=-1` instead of failing the build when the SDK doesn't expose it. Verified by compiling against both SDK 149 and 150 locally, plus an isolated test reproducing the exact "SDK without `is_MSmode()`" case to confirm the fallback branch compiles and returns the sentinel correctly.

## [2.5.17] - 2026-09-08

### Fixed
- **`install.sh`'s FFmpeg self-test missed a real-world DSD failure mode**: `test_ffmpeg_installation()` only checked for `dsd_lsbf`/`dsd_msbf` in `ffmpeg -decoders`, not the `_planar` variants that FFmpeg's `dsf` demuxer actually requests for a real `.dsf` file (DSF is always planar). A build with only the base decoders — e.g. Fedora's `ffmpeg-free-devel` — passed this check while still failing every real DSD file with "Codec not found". Root-caused after a user report of DSD playback going silent on Fedora: the renderer's own custom-built FFmpeg (via this same `install.sh`, full DSD support) had been silently overwritten by the distro package after an unrelated FFmpeg install run — a genuine environment issue, not a code regression, but one this test should have caught. Now checks all four decoders.

## [2.5.16] - 2026-09-08

### Fixed
- **Seek** (PR #91, herisson-88): (1) the Diretta ring is now flushed after the decoder seeks (`DirettaSync::flushForSeek()`, prefill restarts) — before, everything already buffered from the old position kept playing first (up to 0.5 s local / 3 s remote ring), so a seek was heard seconds late and repeated seeks piled up while the reported position had already jumped; (2) the async seek request is consumed with an `exchange()` before the target is read — the old load-then-clear order could drop a seek that arrived in between (scrubbing control points send several per second); (3) a seek while paused is queued and applied on resume instead of being refused ("Cannot seek when not playing"), and cleared on Stop or on a URI change; (4) `Seek` with a non-time unit (`TRACK_NR`) is ignored instead of being applied as seconds. Decoder-level seeking verified with `test_decode --seeks` (harness in the prefetch/tests PR) (5-seek sequences and 30 random rapid seeks on FLAC 16/44, FLAC 24/192, ALAC, MP3; identical output with and without the prefetch thread).
- **Docs** (PR #92, herisson-88): `--thread-mode` table (bit 8 is not `SOCKETNOBLOCK`, it is commented out in the SDK; `FEEDBACKOFFSET` is a 3-bit field), `--cycle-time` default (auto = one MTU of audio, not a fixed 2620 µs), remote buffer defaults (3.0 s / 500 ms, not 1.0 s / 150 ms — conf, README, docs, web UI).
- **Port drift after a hot restart** (opt-in, PR #93, herisson-88): libupnp is built without `SO_REUSEADDR`; with the control point's connections still in `TIME_WAIT` on the configured port, `bind()` fails and libupnp silently takes port+1. It announces the new LOCATION over SSDP — most control points follow, JPLAY keeps its cached address and never reaches the new instance. `--port-strict` / `PORT_STRICT=1` makes `UPnPDevice::start()` wait until the port is bindable again (a bare `bind()` probe every 100 ms, up to 75 s, interruptible, before libupnp is initialised and outside the state mutex); the default keeps libupnp's behaviour, with a warning naming the port actually used, because the wait costs up to a minute without a renderer after every hot restart.
- **FIX profiles work** (PR #94, herisson-88): when the SDK negotiates a fixed cycle (`auto-sdk` does, on a Holo Red: 2 ms), it sends exactly `getCycleSize()` bytes per cycle and expects that much from `getNewStream()`; the renderer's 1 ms buffers left the target silent. The callback buffer is now aligned on the negotiated cycle size after `applyTransferMode()`/`connectWait()` (`alignBufferToNegotiatedCycle()`), with the 44.1 kHz drift accumulator disabled in that mode. Verified on 16/44, 24/44.1 and 24/96 (cycle 2000 µs measured 1997 µs mean, 0 underruns). The alignment applies to every FIX profile, `fixauto` included — whether `fixauto` played with the 1 ms buffers on v2.5.15 was not tested; the log says when the callback size changes, and warns when the cycle is not a whole number of frames.
- **24-bit alignment (pause → resume)** (PR #95, herisson-88): the ring's sample-sniffing S24 detection timed out into `LsbAligned` after ~1 s of silence, and `clear()` — called on pause → resume — forgot the alignment hint while nothing re-set it (resume does not go through `open()`). Pause, resume while the music stays quiet (or all-nonnegative) for more than 48000 samples (~0.5 s at 44.1 kHz stereo), and the ring locked to LSB: full-scale noise once the music came back, on x86 (ARM forced MSB unconditionally, hiding it). A fresh track was not affected — the hint was already set for practically every codec at open. Fix: the hint survives `clear()` (only `resize()` forgets it and its caller re-sets it), the timeout/fallback default is MSB (the only alignment FFmpeg produces), the `#if __aarch64__` special case is gone, the hint is set for every 24-bit track, and `configureRingPCM()` sets it itself whenever a 32-bit container is packed to 24 bits — a 32-bit source on a sink that refuses 32-bit no longer depends on sample sniffing, which picks LSB on real 32-bit data (that is what the ARM force was hiding; x86 played noise there already).
- **Frame-aligned ring pushes** (latent, PR #95, herisson-88): `getFreeSpace()` is `size − used − 1` and the PCM `push*()` clamped to bytes/samples rather than frames, so a push into an almost-full ring could write a partial frame. The producer advances by the bytes actually written, so the byte stream stayed continuous; the damage was in its sample accounting (floor division), which could make the last `sendAudio()` of a callback read up to one frame past the callback buffer and push a garbage frame. With the 50 % throttle the ring never got that full, so this was essentially unreachable in normal operation. Pushes are whole-frame now regardless.
- **EOF drain** (hygiene, not a measured fix, PR #95, herisson-88): `readSamples()` now sends the flush packet, flushes the resampler and serves the FIFO after EOF — FFmpeg's documented end-of-stream sequence. Measured against v2.5.15 on FLAC 16/44, FLAC 24/192, ALAC 24/96 and MP3: frame counts and output hashes are identical, i.e. v2.5.15 was not losing frames on these codecs (they deliver one frame per packet). Kept as correctness-by-contract for codecs that do buffer internally; no measured case where it changes the output.
- **Sink negotiation** (PR #95, herisson-88): `configureSinkPCM()` returns `false` instead of throwing through `open()` (an unsupported PCM format fails the track, not the process; `configureSinkDSD()` still throws). Orders: 32-bit source 32→24→16, 24-bit source 24→32→16, 16-bit source 24→16→32 — 32-bit is never offered first to a 16/24-bit source (v2.4.4, DACs that announce 32 but are physically 24), it is only a last resort on a sink that refuses 24-bit, where it is lossless for us (the ring holds S24 in S32). A 24/32-bit source on a 16-bit-only sink is explicitly truncated (`push32To16`) instead of memcpy'ing 4-byte samples as 2-byte ones; DoP requires an exact 24-bit sink.
- **Logging from the SDK real-time thread** (PR #95, herisson-88): `getNewStream()` no longer touches iostreams for underrun / rebuffering-complete; it raises bits in an atomic mailbox that the decode thread logs.
- **Sink negotiation failure no longer leaves a PLAYING zombie** (PR #95, herisson-88): when the output refuses a track (unsupported format), `process()` tears down like any fatal decode error (STOPPED + track-end callback) instead of a bare `return false`.
- **Log lines never reaching journald** (PR #95, herisson-88): `TimestampedStreambuf` never propagated `std::endl` flushes to the stdio buffer behind `std::cout`; under systemd stdout is a socket (fully buffered), so log lines only surfaced once 4 KB had piled up — and not at all for a quiet renderer. `sync()` override added.
- **Shutdown deadlock on SIGTERM** (PR #96, herisson-88, found during the A/B session): the signal handler called `stop()` and `exit()` from inside the handler, and `exit()` destroyed objects the interrupted main thread was still using — with a condition-variable wait that is `pthread_cond_destroy()` on a live waiter, i.e. a hang until systemd's 45 s timeout and SIGABRT. The handler now only writes to a self-pipe; main does the stop and returns normally.
- Dead `src/sync/` copy of `DirettaSync`/`DirettaRingBuffer` removed (PR #96, herisson-88; not built, had drifted from `src/`).

### Changed
- Tuner drop-ins no longer set a process-wide `CPUSchedulingPolicy=fifo`/`Priority=90` (PR #92, herisson-88), which put every control thread above the audio worker at `RT_PRIORITY` (default 50) and made `NICE_LEVEL` meaningless (nice is ignored under SCHED_FIFO). The renderer sets SCHED_FIFO per thread: the Diretta worker always, the decode thread only when `CPU_DECODE` is set — without it the decode thread is now SCHED_OTHER. Re-run the tuner to apply on an existing host. The unit's `SystemCallFilter=` line gets a comment: keep it, comment it out only for an A/B.
- **Decode thread hysteresis** (PR #96, herisson-88): fill the ring to 70 %, sleep until 30 % (sleep sized from the drain rate, 5–100 ms), instead of a 10 ms poll and a chunk as soon as it dips under 50 % — about 20 wake-ups and 5 decode bursts per second with a 0.5 s ring.
- **`--quiet` is real** (PR #96, herisson-88): stdout is discarded entirely (≈250 raw `std::cout` on the track path no longer become `write(2)` to journald from the decode thread); warnings go to stderr with errors.
- **Stable heap** (PR #96, herisson-88): `mallopt(M_MMAP_THRESHOLD = 32 MB, M_TRIM_THRESHOLD = -1, M_TOP_PAD = 1 MB)` before `mlockall` so the process's buffers stay in the heap and it never shrinks. (An earlier revision asked for a 1 GB threshold, which glibc silently rejects, and a 64 MB top pad, which is per arena and locked under `MCL_FUTURE` — locked RSS went from ~100 MB to 600 MB+. Both corrected after review.)
- Removed the empty 1 Hz "UPnP Thread" and the main thread's 1 Hz poll (PR #96, herisson-88); preload thread demoted to `SCHED_OTHER` on the other cores (it inherited SCHED_FIFO on the decode core); FFmpeg probe capped for every URL.
- Hot path (PR #96, herisson-88): `m_workerActive` stores are release (were seq_cst), stream counter is a plain store, the flow-control condvar is only touched when a DSD producer waits, worker-only state on its own cache line.
- **HTTP prefetch thread** (`PrefetchReader`, PR #96, herisson-88): every HTTP source (except the Audirvana raw-PCM wrapper and the built-in DFF parser) is read by a dedicated `SCHED_OTHER` thread on the `--cpu-other` cores with `avio_read_partial()` — so a slow radio is forwarded as it arrives — up to 4 MB ahead of the demuxer through a custom `AVIOContext` (seeks forwarded as Range requests; own interrupt callback so `stop()` never waits on a stalled read). A preloaded next track is capped at 256 KB until it becomes current (e4c4428: Audirvana's server corrupts the active stream under concurrent multi-MB reads). The decode thread no longer blocks in network reads (opening the URL and Range seeks still run on the calling thread). `--no-prefetch` / `NO_PREFETCH=1` restores the previous behaviour for A/B.
- **FLAC takes the bit-perfect bypass** (PR #96, herisson-88): the decoder's output format decides (FLAC emits packed S16/S32), not the container; ALAC/WavPack stay on the resampler (planar).
- `--cycle-time` accepted range is 100-50000 µs (was 333-10000) (PR #94, herisson-88): the auto value itself is 14 441 µs for 44.1 kHz/24-bit at MTU 3824. Docs, conf and web UI updated; `SINK_BUFFER_MS` and `RAPID_START` added to the web UI and to `install.sh`'s known keys.

### Added
- `dumpStats()` (SIGUSR1) reports the measured `getNewStream()` cadence (mean/min/max/late vs expected cycle) (PR #96, herisson-88).
- `make test-decode` (PR #96, herisson-88): decode any URL through `AudioDecoder` without the SDK and print frame count + hash; `--seeks a,b,c` replays rapid successive seeks like a scrubbing control point.
- `tools/range_server.py` (Range-capable static server — python's `http.server` ignores Range requests, which makes every FLAC seek fail), `tools/make_test_audio.py` (WAV generator + minimal verbatim FLAC writer, no encoder needed), `tools/dsf2dff.py` (lossless DSF → DFF, to compare the FFmpeg and built-in DSD parsers) (PR #96, herisson-88).
- `tests/decode_suite.sh` (real files served over HTTP: full decode with and without the prefetch thread, 5-seek and 30-random-seek sequences, output hashes compared) and `tests/bitexact_suite.sh` (synthetic WAV/FLAC hashed against the source samples) (PR #96, herisson-88).
- `--transfer-mode auto-sdk` (`Sync::configTransferAuto`, the SDK sample host's mode), `--sink-buffer-ms` (`setSink()`'s documented sink buffer time — v2.5.15 passed the computed cycle time there, which stays the default; `0` = sink default), `--rapid-start` (SDK 150) (PR #94, herisson-88). `Sync::connect()` is now given the first `--cpu-audio` core (0 when unpinned, as before; overload selected at compile time, SDK 149 still builds). In `auto-sdk` mode `--cycle-time` is passed as the target cycle (it was ignored there).
- The negotiated profile (cycle, min cycle, cycle size/packets, mode, MS mode, latency, `SinkInfo`) is logged at each `OPEN` (PR #94, herisson-88).

## [2.5.15] - 2026-09-06

### Fixed
- **~50s connection stall (and outright "Failed to set sink" failures) on Diretta Host SDK 150.x** (PR #89). Two distinct bugs, both root-caused by Yu Harada while diagnosing the report:
  1. **`DirettaSync::statusUpdate() override` was an empty stub** (`{}`), silently swallowing the base class's notification that `Sync::connectWait()` waits on. This was the actual cause of the stall — confirmed via a live packet capture during a stall: the real UDP negotiation with the target completed and streamed normally within ~1s the entire time; `connectWait()` was simply never woken up despite the connection already being good, and sat out its full internal timeout every time. Fixed by chaining to the base class: `void statusUpdate() override { DIRETTA::Sync::statusUpdate(); }`.
  2. **`configureSinkPCM()`/`configureSinkDSD()` called `setSinkConfigure()` before `setSink()`** — the wrong order per Yu's explicit guidance ("if you call `Sync::setSink`, you must also call `Sync::setSinkConfigure`" — after, not before). SDK 149's own uninitialized-flag bug apparently tolerated the wrong order; SDK 150 fixed that flag, exposing it. Didn't turn out to be the cause of the reported stall (tested in isolation, no effect), but a real correctness bug per the SDK author, worth keeping fixed regardless. The format `configureSinkPCM()`/`configureSinkDSD()` determine via `checkSinkSupport()`'s trial-and-error is now stashed in a new `m_pendingSinkFormat` member and applied via `setSinkConfigure()` once, right after `setSink()` succeeds in `open()`.

  Confirmed on real hardware (SDK 150_4, DDC-0 target firmware 150_1): `OPEN` → `OPEN COMPLETE` now completes in well under a second on both boot warmup and real playback — matching SDK 149.x behavior — across repeated restarts, with `Stop` during playback transitioning cleanly (`PLAYING → STOPPED`) instead of appearing ignored.

### Added
- **`DIRETTA_SDK_SYSLOG_DEBUG=1` env var** enables the Diretta SDK's own internal syslog output (`DIRETTA::SysLogDiretta`, `Host/SysLog.hpp`) at Debug level, landing in the renderer's own process log. Never wired up before; added at Yu Harada's request while investigating the SDK 150.x stall above ("Is it possible to capture logs from DirettaHost?"). Off by default — verbosity/performance impact untested, no reason to enable in normal use, kept as diagnostic tooling for future SDK-level investigations.

## [2.5.14] - 2026-08-26

### Added
- **GCC16-built SDK variant support + toolchain compatibility check** (slim2diretta issue #10, sheviks). Diretta SDK v149 ships each arch variant built with both GCC15 and GCC16 static libraries (e.g. `libDirettaHost_x64-linux-16v3.a` alongside the existing `x64-linux-15v3`), and sheviks reported the GCC16 build measurably improved sound quality on his setup regardless of the local compiler (tested Clang 22 and GCC16), and asked whether a system-GCC-version check would be worth adding given the untested risk of mixing a GCC16-built static lib with an older host toolchain. `make ARCH_NAME=x64-linux-16v3` (and the aarch64/riscv64 GCC16 equivalents) already worked with no code change — the variant selection was already generic. What was missing was the safety check, ported from slim2diretta v1.4.18: the Makefile now parses the GCC major version embedded in the selected variant name and compares it against the system's actual `gcc -dumpversion`, warning (non-fatal) when the system toolchain is older than a GCC16+ variant, since a static lib built with a newer GCC can reference `libstdc++` symbol versions the installed runtime doesn't have — a failure that would surface at runtime (`GLIBCXX_3.4.xx not found`) rather than at build time, and independent of whether the renderer itself is built with gcc or clang (`LLVM=1` still links against the system libstdc++). The check is deliberately silent for the existing GCC15-vs-older-system combination, which has years of proven field use with no reported issues — only the new GCC16 territory is unverified. Auto-detection still defaults to GCC15 variants; GCC16 remains opt-in via `ARCH_NAME=`. Also added an `ARCH_NAME` environment-variable passthrough in `install.sh`'s `build_renderer()` (mirrors the existing `LLVM=1` convention) — `env ARCH_NAME=x64-linux-16v3 ./install.sh -b` — since the installer had no way to forward it before, leaving anyone using the standard install path with no supported way to try the new variant.

## [2.5.13] - 2026-08-25

### Fixed
- **Crash from a second Ctrl-C/SIGTERM arriving during shutdown** (PR #88, hoorna/Alfred). `signalHandler()` does blocking work directly (renderer stop, thread joins, SDK release), but default `signal()` semantics only block re-delivery of the same signal on the thread already running the handler — every other thread (UPnP, audio, position, Diretta SDK worker) stayed eligible to receive a second SIGINT/SIGTERM while the first was still being handled. If the kernel delivered it to one of those instead of the main thread, `signalHandler()` re-entered concurrently and called `DirettaRenderer::stop()` a second time while the first call was still in progress, joining the same `std::thread` objects from two threads at once — observed as `terminate called without an active exception` / abort after pressing Ctrl-C twice in quick succession during a shutdown that took a few seconds (SDK release, buffer drain, several thread joins). Fixed by having each worker thread block SIGINT/SIGTERM on itself as the first thing it does in its own entry function (`upnpThreadFunc`/`audioThreadFunc`/`positionThreadFunc`/`g_logDrainThread`), so a second signal mid-shutdown can never land anywhere but the main thread. An earlier iteration of this fix instead blocked the signals on the main thread itself across the whole `start()` call, which made the process briefly un-interruptible whenever `start()`'s own indefinite network/target retry loops were active (no thread existed with the signal unblocked during that window) — caught in review and corrected before merge: the main thread now never blocks these signals and stays interruptible for its entire lifetime, including during those retry loops (verified by running the renderer with no reachable Diretta target and confirming Ctrl-C is handled promptly mid-retry).

## [2.5.12] - 2026-08-22

### Fixed
- **`start-renderer.sh`: a failed `ethtool` link-tuning call took down the whole renderer** (reported by Daniel via TuneOS/fedora-audiophile-setup). `TARGET_INTERFACE`/`TARGET_SPEED`/`TARGET_DUPLEX` (v2.4.0) force NIC speed/duplex via `ethtool -s` before the renderer starts. The script runs under `set -e`, and the `ethtool` call itself was unguarded — if `TARGET_INTERFACE` names an interface that doesn't exist (e.g. a stable-naming rename via `.link` files that only takes effect after the next reboot, or any other mismatch), `ethtool` fails, `set -e` aborts the whole script immediately, and the DRUP binary is never even executed. Systemd then saw a bare wrapper-script exit code (75, ethtool's own `EX_TEMPFAIL`) with no indication anything audio-related was involved, and looped `Restart=on-failure` forever. Fixed by wrapping the `ethtool` call so a failure prints a clear, actionable warning (checked with a simulated `ethtool` failure) and falls through to start the renderer regardless — this cosmetic link-tuning step was never a requirement for playback. `DirettaRenderer::start()` already retries `UpnpInit2()` indefinitely with a clear "Network not ready, retrying UPnP init..." log line every 5s if the actual `--interface` binding also isn't ready yet, so the renderer now degrades gracefully (self-heals once the network is ready) instead of crash-looping.

## [2.5.11] - 2026-08-11

### Added
- **Raw packet bypass decoder** (PR #86, hoorna/Alfred). For native PCM streams where the raw FFmpeg packet already matches the output frame size exactly (`block_align == outBytesPerFrame`, little-endian containers — e.g. `pcm_s16le`), `AudioDecoder::readSamples()` now copies demuxed packet bytes directly into the audio path, skipping `avcodec_send_packet()`/`avcodec_receive_frame()` entirely. Falls back to the normal decode path for anything else (big-endian, compressed, or 24-bit where the S32 container size doesn't match). Zero decode overhead, bit-perfect passthrough for the common raw-PCM case.

### Fixed
- **Live stream proxy stalls: recover instead of stopping** (PR #84, hoorna/Alfred). When an internet radio station resets its live stream, a local proxy (Roon, Audirvana) can stall or deliver a truncated packet mid-stream. DRUP used to hard-stop; it now: (1) flushes the codec and continues on a single transient decode error on a live stream (`duration == 0`), capped at 1 consecutive error; (2) on a genuine read stall (`AVIOInterruptCB` deadline hit), reopens the same URL up to 3 times instead of triggering a fatal stop; (3) the stall deadline (`READ_STALL_TIMEOUT_S`) is reduced from 20s to 5s, cutting the audible gap on a real stall from ~21s to ~5s. Reconnect uses the same capture-validate-commit pattern as `preloadNextTrack()` — the new decoder is opened into a local `unique_ptr` while the engine mutex is released (avoiding a ~90s UPnP command freeze during the reopen), then committed under lock only after re-validating that no concurrent `Stop`/`SetURI` changed state — closes a data race on `m_currentDecoder` found during review of an earlier iteration of this fix.
- **Post-reconnect buffer oscillation** (PR #85, hoorna/Alfred). Immediately after a live-stream reconnect (see above), the ring buffer typically holds only ~20-22% — just enough to clear the normal 20% rebuffering threshold instantly, before the decoder has caught up, causing rapid underrun/rebuffering oscillation for minutes. `DirettaSync::requestPostReconnectRebuffering()` now raises the threshold to 50% for the single rebuffering cycle following a reconnect, then reverts to 20%. Tested on `pcm_s24le`/48kHz internet radio via Roon: underruns per session dropped from ~63 to ~6 over a comparable 4h45m run.

## [2.5.10] - 2026-07-23

### Fixed
- **Online-timeout deadlock: audio silent when `waitForOnline` expires**. When a Diretta target takes longer than `ONLINE_WAIT_MS` (2 s) to reach online state — e.g. a slow PLL relock on a first sample-rate switch, or an SDK regression stalling the connection handshake — DRUP entered a deadlock: `sendAudio()` returned 0 due to `!is_online()`, the ring stayed empty, `getNewStream()` kept sending silence, and the target never received real audio to complete the online transition. Fix: a new `m_onlineTimeoutOccurred` atomic flag is set when `waitForOnline` times out. `sendAudio()` bypasses the `!is_online()` guard while this flag is active, allowing the ring to fill. Once the ring reaches the prefill threshold, `getNewStream()` sends real audio to the target; if the target then goes online, playback proceeds normally. The flag is cleared at the next `is_online()` success and reset at the start of each `open()`.

## [2.5.9] - 2026-07-21

Maintenance release. **No change to the audio path** — playback behaviour is identical to 2.5.8.

### Fixed
- **`install.sh`: sudo password prompt after a build-only run** (option 3). `build_renderer()` refreshed the Web UI profiles with a plain `sudo cp`, which always prompts for a password — even during a build-only run where nothing is meant to be installed. It now uses `sudo -n` (non-interactive): the copy runs silently when sudo credentials are cached, and is skipped without prompting when they are not. The profiles are refreshed on the next full install/webui run anyway.

### Changed
- **Licence made explicit per file.** The sources under `src/` carried no licence marker. Added the SPDX identifier so automated licence detection works:

  ```
  // SPDX-License-Identifier: MIT
  // This file is part of DirettaRendererUPnP.
  // See LICENSE for copyright holders and terms.
  ```

  Deliberately **no per-file copyright line**: this project has several copyright holders (see `LICENSE` — Dominique COMET, SwissMontainsBear, Leeeanh) and naming any single one per file would misrepresent authorship. `LICENSE` is unchanged and git history remains the per-line record.
- **Added [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)** for bundled third-party code. `src/FastMemcpy_Avx.h` derives from [FastMemcpy](https://github.com/skywind3000/FastMemcpy) by Linwei (skywind3000) but carried only a one-line author comment — no copyright notice and no licence text, which its MIT licence requires in redistributions. The notice now reproduces the upstream MIT terms verbatim, states which file it covers, and makes clear that the audio-specific SIMD variants are this project's own work covered by `LICENSE`. The third-party file itself is untouched, and FastMemcpy has been added to the README's Third-Party Components list, where it was missing.

**Licence terms are unchanged (MIT).** These changes only make existing terms explicit and satisfy an attribution requirement that was already in force.

## [2.5.8] - 2026-07-06

### Added
- **DoP (DSD over PCM) output mode** (`--dop` CLI flag, issue #80 requested by yama3kzh). For DACs that receive Diretta PCM but decode DoP natively (e.g., connected via I2S or S/PDIF passthrough at the target), `--dop` causes DSD streams to be transmitted over the Diretta PCM channel as standard 24-bit DoP frames instead of native Diretta DSD. Encoding: 2 DSD bytes per channel packed into a 24-bit PCM word with alternating 0x05/0xFA markers in the MSB byte (standard DoP v1.1 format). Sample rate mapping: DSD64→176.4kHz, DSD128→352.8kHz, DSD256→705.6kHz, DSD512→1.4MHz. Ring buffer operates in PCM mode (24-bit packed, silence=0x00); DoP marker state resets cleanly on each track start via `clear()`. No change to PCM or native DSD paths; the flag is a no-op when playing PCM. Format transition logic (DSD64→DSD128, DSD→PCM) uses the existing full close/reopen sequence since the underlying source format is still DSD.
- **`--dop-msb` flag** (issue #80). For DACs whose DoP decoder expects MSB-first DSD payload in 24-bit DoP frames (rather than the LSB-first default from DSF files), `--dop-msb` enables intra-byte bit reversal of each DSD byte before packing into DoP frames. The reversal uses a static 256-entry lookup table in `DirettaRingBuffer` — zero branches and zero heap allocations in the audio hot path. `--dop-msb` implies `--dop`. Verbose mode prints the first few DoP pushes with raw DSD bytes for diagnosis. Also accessible as `DOP=msb` in the config file and as a third option in the web UI DSD Output Mode selector.

### Fixed
- **DoP: silence during stabilisation uses plain PCM 0x00 for all modes** (issue #80). `getNewStream()` fills all silence periods (prefill, stabilisation, underrun) with `memset(0x00)` in all modes, including DoP. The working reference path (MinimServer/Asset UPnP pre-encode DSF to DoP at the source, sending 176.4kHz PCM to DRUP with `isDoPMode=false`; DRUP sends PCM 0x00 silence and the DAC locks on the first real audio frame) uses no DoP markers during silence. A DoP-specific silence generator (`[0x69, 0x69, marker]` per channel with alternating markers, tracked by `m_doPSilenceMarkerState`) was tried in an earlier revision but did not resolve "music + constant hiss" on the SFORZATO DAC-01 or HOLO Audio targets — the pre-audio marker sequence appears to disturb these DACs' DSD demodulators before real audio starts. Reverted to plain `memset(0x00)` — `m_doPSilenceMarkerState` and its reset in `configureRingPCM()` have been removed. Verbose mode (`--verbose`) now logs the first 5 ring pops with hex-decoded marker and DSD bytes (`[DoP POP #N]`) for field diagnosis of DoP lock issues.
- **DoP: stabilisation silence count inflated 30× by wrong cycle-time formula** (issue #80 — secondary contributor). The stabilisation in `getNewStream()` computed cycle time as `efficientMTU / bytesPerSecond`. For DoP at 176.4kHz (1056-byte buffers, MTU=1500): 1497 / 1,058,400 × 1e6 = **1.4 µs** instead of ~1 ms, inflating the required buffer count to 70,000+ (capped at 3000) → ~3 s of silence instead of 100 ms. Fixed (commit `912a177`) to use `currentBytesPerBuffer`. Same fix applied to the DSD branch.
- **DoP: even-frame invariant for ring pops and drift compensation** (issue #80). Two defensive changes ensure the ring read position is always at a 0x05-aligned (even-indexed) DoP frame so any silence→audio transition resumes with a clean 0x05 marker: (1) **`pushDSDToDoP` even-frame guard** (`if (pcmFrames % 2 != 0) pcmFrames--;`, commit `209365f`) — every push writes an even number of PCM frames, leaving `m_dopMarkerState` at `false` (0x05) after each push and keeping ring content always at even × 6 bytes; (2) **44.1k drift corrector in DoP mode** — at 176.4kHz the accumulator receives 400 units/call (176400 % 1000 = 400) and fires at threshold to add an extra frame compensating for the non-integer 176.4 frames/ms; in DoP mode the threshold changes 1000→2000 and the bonus 1→2 frames, so every corrector firing adds 178 frames (even) instead of 177 (odd); average buffer rate is unchanged (2 frames / 2000 units = 1 frame / 1000 units). Together, all pops from the ring to the Diretta stream are even-frame counts, keeping the first real audio frame after any silence period at a predictable 0x05 marker. Unit test `test_pushDSD_dop_marker_phase_invariant` covers the push-side invariant.
- **DSD / DoP stabilisation divide-by-zero** (issue #80). `configureRingDSD()` never stored `m_sampleRate` or `m_bytesPerSample` for DSD mode. When the first track is DSD, both were 0, causing a divide-by-zero in the DSD-branch cycle-time formula inside `getNewStream()`. Fixed by storing `byteRate * 8` and `1` respectively at the end of `configureRingDSD()`.
- **DoP: DSD byte pair packed in wrong order — root cause of "music + constant hiss"** (commit `233b520`, issue #80, confirmed by Dominique on HOLO Audio Spring 3 / DDC-0 and by yama3kzh on SFORZATO DAC-01 / Volumio Preciso). `pushDSDToDoP()` was writing each DoP 24-bit word as `[DSD_byte_N, DSD_byte_N+1, marker]` instead of the correct `[DSD_byte_N+1, DSD_byte_N, marker]`. Per DoP v1.1 the 24-bit PCM word carries bits[23:16]=marker, bits[15:8]=DSD_byte_N, bits[7:0]=DSD_byte_N+1; in little-endian memory this means byte[0]=DSD_N+1, byte[1]=DSD_N, byte[2]=marker — the opposite order from what was written. The framing was correct (DAC showed DSD2.8MHz / DoP lock detected), so the DAC accepted the stream; however the two DSD bytes within every frame were transposed, breaking the PDM correlation at byte boundaries and producing the characteristic "music audible + constant high-frequency hiss" symptom. Fix: a two-line swap in the `pushDSDToDoP()` output loop. This matches the MinimServer / Asset UPnP reference implementations. Note: after long sessions with the incorrect encoding, a Diretta target may enter a stale lock state; switching modes or restarting the target resets it.
- **CPU affinity: cores silently rejected as invalid on AMD Ryzen with HT/SMT disabled** (reported by Kiran on a Ryzen 7730U running AudioLinux). `sysconf(_SC_NPROCESSORS_ONLN)` returns the *count* of online CPUs (8 on a Ryzen 7730U with HT off), which DRUP incorrectly used as the maximum valid CPU ID. With SMT disabled, Linux takes the odd-numbered logical CPUs offline and keeps the even-numbered ones active (0, 2, 4, ..., 14) — so cores 10, 12, 14 are perfectly valid but were rejected as `>= 8`. The validation silently cleared `config.cpuAudio/Decode/Other`, disabling DRUP's per-thread `pthread_setaffinity_np` calls entirely. Fix: new `getOnlineCpus()` helper reads `/sys/devices/system/cpu/online` and validates against actual set membership. Falls back to `0..N-1` if the file is unreadable. Same fix applied to slim2Diretta v1.4.10.
- **`install.sh`: FFmpeg check falsely reported `[MISSING] mov`** — `ffmpeg -demuxers` in FFmpeg 8.x lists the QuickTime demuxer as `mov,mp4,m4a,3gp,3g2,mj2` (alias group); the post-build check searched for `" mov "` (space on both sides) which never matches because the alias list is comma-separated. Fixed to `grep -qE " ${dem}[ ,]"`. The demuxer was always compiled in; only the check message was wrong.
- **`install.sh`: FFmpeg decode test failed on every minimal build** — the test used `-f lavfi -i "sine=..."` which requires the `lavfi` demuxer and `sine` source filter, neither of which is included in the minimal audio-only configure profile. Every minimal build would print a false-positive `[WARNING] FFmpeg decode test failed`. Replaced with a silent `s16le` byte-pipe that works with the minimal profile.
- **`install.sh`: WebUI profiles not refreshed after `--build` / option 3** — `build_renderer()` now detects whether the WebUI is already installed and copies the updated profile JSON files after each build.

## [2.5.7] - 2026-07-01

### Fixed
- **`install.sh`: FFmpeg 8.1+ fails to configure without `udp` in the protocol list** (issue #81, reported by sheviks). FFmpeg 8.1+ introduced a compile-time dependency on the `udp` protocol (likely via `hls`); configuring without it caused the build to fail. Added `udp` to both `get_ffmpeg_configure_opts` (legacy full build) and `get_ffmpeg_8_minimal_opts` (minimal build). No change to the DRUP binary itself.

### Changed
- **`install.sh`: FFmpeg menu overhauled** — FFmpeg 5.1.2 (2022, unmaintained) removed; FFmpeg 8.x bumped from 8.0.1 to 8.1.2; new option added for FFmpeg 7.1.1 minimal audio-only build (same configure as the 8.x minimal, recommended for Pi and low-RAM systems); RPM Fusion option description updated to clarify it installs the distro-maintained version with automatic security updates. Version numbers are now defined as named constants (`FFMPEG_7_VERSION`, `FFMPEG_8_VERSION`) at the top of the script — bumping a version is a one-line change. Final menu: (1) FFmpeg 7.1.1 full, (2) FFmpeg 7.1.1 minimal, (3) FFmpeg 8.1.2 minimal [default], (4) RPM Fusion / system packages.

## [2.5.6] - 2026-06-24

### Fixed
- **Boot hang: Target stuck in stale idle-mode when powered on before DRUP** (PR #79 by hoorna/Alfred). When a Diretta Target has been idle for more than a few minutes before DRUP starts, it can enter a stuck idle-mode: it accepts the SDK connection but never reaches a streaming-capable state — LEDs blink fast indefinitely and no UPnP renderer can claim it. The only escape was an external UPnP `AVTransport:Stop` command, which triggered the idle-release timer (~5 s), which in turn called `release()` and let the Target reset. Root cause is a state-machine bug in the Target firmware (confirmed independently of OS, SD card, predecessor client, and shutdown cleanliness). The previous warmup (`open()` → `stopPlayback()`, commit `0d1279b`) left the SDK connection open after boot; if Target was already stuck when we connected, the warmup just trapped us in the same state. The fix holds the SDK connection open for 6 seconds then calls `release()` cleanly, which is sufficient for Target to exit the stuck mode. The first real play then does a fresh cold connect. Trade-off: boot is ~6 s longer, and the first play pays a small cold-connect cost (~500 ms–2.5 s observed); both are well under the original ~5 s first-play glitch that motivated the warmup. All other playback paths (track changes, quick-resume, idle release timer, renderer switching) are unaffected.

## [2.5.5] - 2026-06-18

### Fixed
- **Build: hard `SIGILL` (invalid opcode) on Zen3/Zen2 "Ryzen 7000" mobile CPUs** (reported by Didier/ds21 on a Topton FU02 / Ryzen 7 7730U). The Makefile's Zen4 auto-detection used a model-name regex (`Ryzen.*(5|7|9).*7[0-9]{3}…`) to select the SDK library variant. AMD's mobile branding reuses the "Ryzen 7000" *number* for older silicon — the Ryzen 7 7730U is Barcelo (Zen3, no AVX-512), the Ryzen 5 7520U is Mendocino (Zen2) — so those chips matched the Zen4 rule and got the `x64-linux-15zen4` SDK lib plus `-march=znver4`, both of which emit AVX-512 instructions the CPU cannot execute. The process core-dumped with `status=4/ILL` the instant the SDK's `DIRETTA::Connection` constructor ran (stack trace `#0 _ZN7DIRETTA10ConnectionC2Ev`), before any audio or network activity, and systemd restart-looped it indefinitely (restart counter observed at 830). The fallback AVX-512 feature check that would have caught this was only consulted when the model-name regex returned 0, so it never ran for these parts. Fix: a genuine Zen4 always has AVX-512, so a hard guard now forces `IS_ZEN4=0` whenever `/proc/cpuinfo` lacks the `avx512` flag — such CPUs correctly fall through to the AVX2 (`x64-linux-15v3`) variant. Real Zen4 (7700X etc.), Intel AVX-512 (→ `v4`), and plain AVX2 boxes (→ `v3`) are all unaffected. Existing wizard/`install.sh` users on an affected CPU just need to `git pull` and re-run `./install.sh` (or rebuild once with `make ARCH_NAME=x64-linux-15v3`).

## [2.5.4] - 2026-06-18

### Fixed
- **Web UI: duplicate `KEY=VALUE` lines accumulating in `/etc/default/diretta-renderer` on every save** (PR #75 by hoorna/Alfred, found while investigating a `--cpu-other 0` pinning failure on a Raspberry Pi 4). `ShellVarConfig.save()` in `webui/config_parser.py` matched assignment lines with `^#?\s*([A-Z_][A-Z0-9_]*)=`, so a commented-out *example* line such as `#CPU_AUDIO=2` was treated as an active setting and rewritten as `CPU_AUDIO=2`; and with no `key not in written_keys` guard, every occurrence of a key was rewritten rather than just the first. Combined with `install.sh`'s migration `sed`, which used an unbounded `s|^#\?KEY=.*|KEY=val|` and therefore activated *every* `#KEY=...` example line in the freshly-copied config, a single web-UI save could leave three identical `CPU_AUDIO=...` lines — growing on each subsequent save (confirmed in the wild on Dominique's host: three `CPU_AUDIO=8` lines; harmless only because systemd `EnvironmentFile=` applies last-wins). The fix: (1) `config_parser.py` now matches only active (uncommented) assignments, updates the first occurrence per key, drops later active duplicates, and preserves commented example lines untouched; (2) `install.sh`'s migration `sed` is bounded to the first match per key with `0,/pattern/{s|...|}`; (3) new `webui/test_config_parser.py` adds stdlib-`unittest` regression coverage (commented-line preservation, duplicate collapse, idempotency, append-new-key, comment/blank preservation — 5/5 pass, no new deps). The shell wrappers already trimmed defensively per element, so this was a cosmetic-but-unbounded on-disk growth bug, not a functional one. Symmetric fix shipped in slim2Diretta v1.4.7.
- **CPU tuner: `--cpu-*` thread pinning failed with `EINVAL` when a flag referenced a core outside the isolated set** (PR #77; root cause analysis and Pi 4 testing by hoorna/Alfred, x86+SMT testing by Dominique). The `diretta-renderer-tuner.sh` (and `-nosmt`) generated systemd slice confined the service to `AllowedCPUs=${RENDERER_CPUS}` (the isolated renderer cores only). DRUP then pins its own threads via `--cpu-audio`/`--cpu-decode`/`--cpu-other` (#68): when any flag named a core *outside* that cpuset — typically a housekeeping core such as `CPU_OTHER=0` — the kernel rejected the `sched_setaffinity` call with `EINVAL`. A second problem compounded it: the tuner's `ExecStartPost=distribute-diretta-threads.sh` round-robin overwrote whatever pinning *did* land. The cgroup `AllowedCPUs` is static (baked at install) while `CPU_*` is dynamic (web-UI editable, then restart), so widening the slice to all cores at install time would permanently relax isolation — and on x86 pull the housekeeping core's SMT siblings into the cpuset — even for users who never set a `--cpu-*` flag. Fix: the tuner keeps the slice **strict** and drops the conflicting `ExecStartPost`; `start-renderer.sh` reconciles the cpuset at every start via `systemctl set-property --runtime`, to a deterministic target — the tuner-baked renderer cores plus exactly whatever `CPU_*` references (or the baked cores alone when no `CPU_*` is set). The base value is read from the slice unit file (`FragmentPath`), not from the live `AllowedCPUs` property, so a `--runtime` override left by a previous start (these persist across `systemctl restart`, only a reboot clears them) cannot leak: clearing `CPU_*` and restarting within one boot correctly restores strict isolation. Net result vs. the install-time-widening alternative (#76, superseded): strict isolation is preserved when no `--cpu-*` flag is used, no SMT-sibling leak on x86, and the cpuset always matches the live config.

## [2.5.3] - 2026-06-12

### Fixed
- **Web UI: comma-separated values are canonicalised at save time** (reported by Dominique while wiring `IRQ_INTERFACE` through the fedora-audiophile-setup stable-naming refactor on 2026-06-02). A user typing `eth-diretta, eth-lan` in the web UI used to persist that literal string — natural for free-text input but cosmetically inconsistent with the documented `enp1s0,enp2s0` form. The shell wrappers (`start-renderer.sh` and the same logic mirrored in `install.sh`) already trim defensively per-element (`tr -d ' '`), so this was not a functional bug; IRQ pinning worked regardless. The fix eliminates the cosmetic divergence on disk and protects any future consumer of `/etc/default/diretta-renderer` that reads the file without trimming. Applied to the five known comma-list fields: `IRQ_INTERFACE`, `IRQ_CPUS`, `CPU_AUDIO`, `CPU_DECODE`, `CPU_OTHER` (full profile); `CPU_AUDIO`, `CPU_DECODE`, `CPU_OTHER` (minimal profile — IRQ tuning belongs to the downstream distro on that flavour). Idempotent: values that are already canonical pass through unchanged, so configs only get rewritten when the user explicitly opens and saves the form. Symmetric fix shipped in slim2Diretta v1.4.2.

### Changed
- **Profile-driven normalization machinery in the web UI save handler** — setting JSON declarations gain an optional `"normalize"` field. Currently the only supported rule is `comma_list` (`re.sub(r'\s*,\s*', ',', value.strip())`), but the structure is in place for any future per-field input canonicalisation (e.g. lowercase MAC, trim whitespace, normalize boolean strings). Adding a future comma-list field to either profile is one line of JSON; no Python change needed.

## [2.5.2] - 2026-06-04

### Changed
- **`install.sh`: `--allowerasing` on FFmpeg `dnf install` and low-RAM warning before LTO compile**. Two small UX improvements; no functional change to the DRUP binary itself. (1) `install_ffmpeg_rpm_fusion` and `install_ffmpeg_system` now pass `--allowerasing` to `dnf install` so dnf can cleanly swap between `ffmpeg-free` / `ffmpeg-free-devel` (Fedora's default packages) and `ffmpeg` / `ffmpeg-devel` (RPM Fusion) when the user re-runs the installer with a different choice — previously the install failed on a "conflicting requests" error that the user had to resolve by hand. (2) A new `check_compile_ram()` helper is invoked at the start of `build_ffmpeg_8_minimal` and `build_ffmpeg_from_source`. The FFmpeg 8 LTO link stage can peak around 4–6 GB; on a 4 GB box without swap the linker was silently OOM-killed and the build ended on a vague error. The helper warns (does not block) when `MemTotal < 8 GB` and prints the exact commands to create / activate / remove a temporary swap file. We don't create one automatically, on purpose — audiophile setups run swap-less by design.

---

## [2.5.1] - 2026-05-24

### Fixed
- **Permanent hang on live radio stream stall via Roon proxy** (reported by hoorna/Alfred for Mother Earth Radio Classic via Roon): When Roon serves an internet radio station via its local HTTP proxy, the TCP connection stays alive (keepalives) even when the upstream CDN or station stops sending audio. `av_read_frame()` blocks indefinitely on such a connection — the existing 30-second FFmpeg I/O timeout does not fire because TCP keepalives prevent a socket-level timeout. The ring buffer empties, `getNewStream()` enters rebuffering mode, and the renderer never recovers: Diretta Link LEDs keep blinking, the Roon playing-time counter runs on, and no UPnP command has any effect. The fix registers an `AVIOInterruptCB` on the `AVFormatContext` before `avformat_open_input()`. In each `readSamples()` call, a per-call deadline (`now + 20 s`) is written to an atomic before `av_read_frame()` and cleared to zero after it returns. The callback checks the deadline on every FFmpeg I/O poll; when `now >= deadline` it returns 1, causing `av_read_frame()` to abort with `AVERROR_EXIT`. A new `m_readTimeout` flag (analogous to v2.4.5's `m_decodeError`) is set, and `process()` detects it before the `samplesRead == 0` guard and triggers an immediate clean stop: preload thread joined, next-track state cleared, `m_state = STOPPED`, `m_trackEndCallback()` fired. The UPnP controller (Roon) receives the correct STOPPED state, the playing-time counter freezes, and the Diretta target is fully released — identical observable behaviour to the v2.4.5 corrupt-packet fix. The interrupt callback is zero-cost during normal playback (deadline is 0, first branch returns immediately). The `triggerFatalStop` lambda in `process()` is shared between the decode-error and read-timeout cases, eliminating the duplicate 14-line teardown.

## [2.5.0] - 2026-05-23

### Added
- **`mlockall` at startup**: DRUP now calls `mlockall(MCL_CURRENT | MCL_FUTURE)` early in `main()`, just after the CPU-affinity validation block and before the main thread is pinned / any worker is spawned. All of the process's pages — code, heap, stack, and every page allocated thereafter — are locked into RAM for the lifetime of the binary. No page of DRUP can be swapped out, evicted from the page cache, or trigger a major/minor page fault that would otherwise stall the audio thread despite SCHED_FIFO + CPU pinning + isolcpus. This is the same memory-locking discipline JACK and PipeWire perform in RT mode, and it closes the last non-deterministic source of stalls (memory pressure / cache reclaim) for a CONFIG_PREEMPT_RT + isolated-CPU host. On `EPERM` (e.g. CLI run without privileges), a `LOG_WARN` is emitted and the binary continues; no behavioural change otherwise. The "Memory locked in RAM (mlockall MCL_CURRENT|MCL_FUTURE)" line is visible in the journal on every successful startup. RSS becomes a hard floor for the process — on this binary that's a few MiB and entirely negligible on any host running DRUP.

### Changed
- **`systemd/diretta-renderer.service`**: added `CAP_IPC_LOCK` to both `AmbientCapabilities` and `CapabilityBoundingSet`, and added `LimitMEMLOCK=infinity`. Without these, `mlockall` would fail with `EPERM` even though the unit runs as root — `CapabilityBoundingSet` strips any capability not listed (the user-supplied root identity does not grant capabilities that are bounded out), and `LimitMEMLOCK` is checked before `CAP_IPC_LOCK` allows it to be ignored. Comment block reorganised to explain each capability and the new resource-limit section. New installs (and any user copying `systemd/diretta-renderer.service` to `/etc/systemd/system/` over an existing unit) will pick this up automatically; users running an older locally-modified unit need to merge in these lines and `systemctl daemon-reload`.

## [2.4.5] - 2026-05-20

### Fixed
- **Lossy radio (AAC/MP3) white noise on 24-bit-limited DACs — S24 alignment** (companion to the v2.4.4 sink cap, reported by Laurent for France Musique AAC via JPLAY iOS on a TEAC UD-701N): the v2.4.4 cap fixed the sink negotiation (DRUP correctly asks for 24-bit) but the `s24Alignment` hint was still left as `Unknown` for lossy codecs — their decoder output is `AV_SAMPLE_FMT_FLTP` (float), which matches none of the three pre-existing branches (`PCM_S24LE/BE`, `FLAC/ALAC`, `sample_fmt == S32/S32P`). With the hint missing, `DirettaRingBuffer` had to auto-detect alignment on the first push and could pick `LsbAligned` on dynamic/silent content, producing white noise on 24-bit-only DACs. The resampler always converts a 24-bit lossy stream to `AV_SAMPLE_FMT_S32` (data in the upper 24 bits = MSB-aligned), so a 4th branch now marks such codecs as `MsbAligned` explicitly, using the same `AV_CODEC_PROP_LOSSY` codec-descriptor check as the v2.4.4 cap.
- **Renderer zombie state on corrupt PCM packet from radio stream**: A corrupt packet mid-stream caused `avcodec_receive_frame()` to return an error after some samples had already been decoded in the same `readSamples()` call. Because the error check was guarded by `samplesRead == 0`, it was silently skipped, leaving the decoder flagged as failed while the renderer kept running — producing silence and ignoring all subsequent UPnP commands. The fix moves the decode-error check before the `samplesRead == 0` guard so it fires regardless of partial reads. On detection, the preload thread is joined, next-track state (`m_nextDecoder`, `m_nextURI`, `m_nextMetadata`, `m_formatChangePending`) is cleared, and `m_state` is set to `STOPPED` before firing `m_trackEndCallback()` — mirroring the normal EOF teardown's state-then-callback ordering (intentionally without the end-of-track drain delay, since a corrupt packet is not a clean end), so the UPnP controller (including Roon) sees the correct state before transitioning. (PR #72 by hoorna/Alfred)

---

## [2.4.4] - 2026-05-16

### Fixed
- **Lossy radio streams (AAC/MP3) silent on 24-bit-limited DACs** (reported by Dominique for a friend's TEAC UD-701N on AudioLinux): FFmpeg decodes lossy codecs (AAC, MP3, Vorbis, Opus, AC-3, WMA…) into a float buffer (`FLT`/`FLTP`), which the bit-depth detection in `AudioEngine.cpp` mapped to 32-bit. That float is FFmpeg's internal calculation format, not a real 32-bit source — a 192 kbps AAC web radio (e.g. France Musique `francemusique-hifi.aac`) has far fewer than 16 effective bits. The bogus 32-bit value made `configureSinkPCM()` negotiate `FMT_PCM_SIGNED_32` with the sink; DACs that advertise 32-bit at the Diretta target level but are physically limited to 24-bit (e.g. TEAC UD-701N) then played silence or noise. Lossy codecs are now capped at 24-bit (transparent — their effective resolution is well below 24-bit, and every DAC accepts 24-bit). Lossless codecs (FLAC/ALAC/PCM) are identified via FFmpeg's codec descriptor props (`AV_CODEC_PROP_LOSSY` without `AV_CODEC_PROP_LOSSLESS`) and left untouched, so genuine 24/32-bit files still negotiate their real depth.

---

## [2.4.3] - 2026-05-11

### Changed
- **FFmpeg 8 minimal build: drop `--enable-small`, add `--enable-lto`** (Issue #70 reported by sheviks): The minimal FFmpeg 8.x configure flags in `install.sh` previously included `--enable-small`, which silently downgrades compiler optimization from `-O3` to `-Os` (GCC) / `-Oz` (Clang). With all the `--disable-everything` + selective `--enable-*` already trimming the build, `--enable-small` provided negligible size benefit while measurably hurting performance in the audio hot path (FLAC/AAC/PCM decoders, format conversions). Replaced with `--enable-lto` to align with the legacy/full FFmpeg build configuration and give the decoders the same `-O3 + LTO` treatment. Users who built FFmpeg via `install.sh` should recompile to benefit from the change.

---

## [2.4.2] - 2026-05-08

### Added
- **`--cpu-decode` option** (PR #68 by Daniel/Koala887): a third CPU-affinity granularity that pins the renderer's audio thread (HTTP receive + FFmpeg decode) to its own dedicated core, separate from the Diretta SDK worker (`--cpu-audio`) and from the lighter UPnP/position/main threads (`--cpu-other`). When `--cpu-decode` is set, the audio thread is also raised to `SCHED_FIFO` real-time priority (using `RT_PRIORITY`), since the dedicated core makes that safe. Falls back to `--cpu-other` when `--cpu-decode` is empty (no behavioural change for existing setups). Cross-core overlap warnings are emitted for all three combinations (audio/decode, audio/other, decode/other). Also exposed in the configuration file as `CPU_DECODE` and in the web UI (full and minimal profiles) under "CPU Affinity".

### Fixed
- **`ProtectKernelTunables=true` blocked IRQ affinity** (PR #68 by Daniel/Koala887): the systemd unit's `ProtectKernelTunables=true` directive prevented `start-renderer.sh` from writing to `/proc/irq/N/smp_affinity_list`, silently breaking the `IRQ_INTERFACE` / `IRQ_CPUS` feature shipped in v2.4.0. The directive is now commented out so the wrapper can apply the requested IRQ affinity. The other systemd hardening directives (ProtectKernelModules, ProtectKernelLogs, ProtectControlGroups, etc.) remain in place — only the kernel-tunables protection is relaxed, and only because the wrapper script genuinely needs to write to `/proc/irq/`.
- **Install script: stop service before replacing binary** (PR #69 by Daniel/Koala887): `install.sh` now detects whether `diretta-renderer.service` is currently running, stops it before copying the new binary into `/opt/diretta-renderer-upnp/`, and restarts it once the install completes. Previously, reinstalling on top of a running service silently failed because `cp` cannot overwrite a file held open by systemd, leaving the old binary in place until the next reboot.

---

## [2.4.1] - 2026-05-03

### Added
- **Minimal web UI profile** (`webui/profiles/diretta_renderer_minimal.json`): An alternative profile alongside the existing `diretta_renderer.json`, intended for downstream distributions that manage system-level tuning through their own framework (GentooPlayer, AudioLinux, etc.). The minimal profile drops everything that's wrapper-level system tuning — SMT toggle, NIC link tuning (`TARGET_INTERFACE` / `TARGET_SPEED` / `TARGET_DUPLEX`), IRQ affinity (`IRQ_INTERFACE` / `IRQ_CPUS`), and process priority shell vars except `RT_PRIORITY` (which is application-level via `--rt-priority` and remains exposed). It keeps everything that's strictly DirettaRendererUPnP application configuration: target, name, port, interface, gapless, minimal-UPnP, CPU affinity, buffer sizes, RT priority, and Diretta SDK options. Distributions can simply point their packaging at the `_minimal.json` profile instead of the default one. The full profile remains the default for self-install on a generic Linux distribution.
- **2.5 GbE option in `TARGET_SPEED`**: The "Advanced Network Settings" web UI dropdown now includes a `2500 Mbit (2.5 GbE)` choice alongside the existing 10 / 100 / 1000 options, for hosts equipped with 2.5 GbE NICs (Realtek RTL8125, Intel I225/I226, etc.). `ethtool` will refuse the value if the underlying NIC doesn't support it, and the launcher already logs a warning in that case — no functional change to the wrapper itself. The `.conf` comment is updated accordingly.
- **Minimal tarball release script** (`scripts/make-minimal-tarball.sh`): At release time, this script produces a `*-minimal.tar.gz` source archive from the current HEAD (or any tag passed as argument) where `webui/profiles/diretta_renderer.json` is the minimal profile content and `diretta_renderer_minimal.json` is removed. Intended to be uploaded as an additional asset on each GitHub Release alongside the standard tarball, so downstream distributors who ship by consuming the source archive (GentooPlayer, AudioLinux, etc.) can pick the minimal flavor without any packaging-side modification. By default the script also strips the " (Minimal)" suffix from `product_name` for a clean web UI label; set `STRIP_SUFFIX=0` to keep it.

---

## [2.4.0] - 2026-04-30

### Added
- **Target network link tuning** (PR #67 by Daniel/Koala887): New web UI section under "Advanced Network Settings" that forces the speed and duplex of the host NIC used to reach the Diretta target via `ethtool`. Some audiophile users report perceived sound-quality differences when constraining the link to a specific speed (typically 100 Mbit). Configurable via `TARGET_INTERFACE`, `TARGET_SPEED` (10 / 100 / 1000), and `TARGET_DUPLEX` (half / full) in the config file or web UI; leave `TARGET_INTERFACE` empty to keep the default behaviour. Requires the `ethtool` package, now added to the base dependency list installed by `install.sh` (dnf/apt/pacman). The launcher logs a clear warning and skips link tuning if `ethtool` is missing instead of failing silently. Web UI and `.conf` comments include a bandwidth-vs-format reminder so users don't accidentally pick a link speed too narrow for hi-res PCM or DSD (10 Mbit safe up to ~96 kHz PCM only; 100 Mbit comfortable through DSD256 but underruns from DSD512 onward; 1000 Mbit required for DSD1024).
- **IRQ affinity for the target NIC(s)**: New `IRQ_INTERFACE` / `IRQ_CPUS` config keys (also exposed in the web UI under "Advanced Network Settings") that pin all hardware interrupts of one or more NICs — including MSI-X queues — to a specific CPU list at service start. `IRQ_INTERFACE` accepts either a single name (e.g. `enp1s0`) or a comma-separated list (e.g. `enp1s0,enp2s0`) to cover hosts with separate NICs for the upstream source (LMS/Roon) and the Diretta target. Pairs naturally with `--cpu-audio` to keep network IRQ activity off the audio worker core, a known source of jitter on busy LANs. The launcher walks `/proc/interrupts`, applies the affinity to every IRQ matching any listed interface name, and logs a summary like `IRQ affinity for enp1s0,enp2s0 -> CPU(s) 0-5: 12 pinned, 2 skipped (managed/read-only)`. Kernel-managed IRQs that refuse runtime reassignment are reported as "skipped" without failure. Documented alongside an expanded section on `isolcpus=` kernel cmdline tuning in `docs/CONFIGURATION.md`.
- **SMT (Hyper-Threading) toggle at service start**: New `SMT` config key (also in the web UI under "CPU Affinity") accepting `on` / `off` / `forceoff` / empty (no change). The wrapper writes the chosen value to `/sys/devices/system/cpu/smt/control` before launching DRUP, so any subsequent `CPU_AUDIO` / `CPU_OTHER` pinning sees the right topology. Setting is system-wide and non-persistent across kernel reboots — the wrapper re-applies it on every service start. BIOS-level locks are detected and reported as a warning rather than a failure. The accompanying `.conf` and web UI text spell out the gotchas: the rest of the host shares this setting, and CPU lists referencing logical CPUs that disappear under SMT off must be reviewed.

---

## [2.3.0] - 2026-04-28

### Added
- **Multi-core CPU affinity** (`--cpu-audio`, `--cpu-other`): Both options now accept either a single core (e.g. `3`) or a comma-separated list (e.g. `3,4` or `6,7,8`). When multiple cores are specified, the kernel scheduler can move the thread within that set. Config file variables `CPU_AUDIO` and `CPU_OTHER` accept the same syntax. Single-core values remain fully compatible with previous versions. (Requested by Vlad)
- **Configurable buffers** (`--pcm-buffer-seconds`, `--pcm-remote-buffer-seconds`, `--dsd-buffer-seconds`, `--pcm-prefill-ms`, `--pcm-remote-prefill-ms`, `--dsd-prefill-ms`): All six buffer / prefill values are now exposable via CLI, config file (`PCM_BUFFER_SECONDS`, `PCM_REMOTE_BUFFER_SECONDS`, `DSD_BUFFER_SECONDS`, `PCM_PREFILL_MS`, `PCM_REMOTE_PREFILL_MS`, `DSD_PREFILL_MS`), and web UI under "Buffer Configuration (Advanced)". Leave empty to use defaults. Allows tuning latency vs stability for specific setups. (Requested by Vlad, previously planned on the roadmap)

### Fixed
- **Audirvana internet radio playback failure** (`Invalid sample_rate found in mime_type "audio/L16"`): Audirvana Studio relays internet radio streams as raw s16be PCM via Content-Type `audio/L16` but omits the mandatory `rate=` parameter (RFC 2586 violation). FFmpeg's `s16be` demuxer parses the HTTP Content-Type before applying user-supplied options, sees `audio/L16` without `rate=`, and returns `AVERROR_INVALIDDATA` — so simply forcing `sample_rate=44100` and `channels=2` had no effect. The fix detects Audirvana's specific URL pattern (`/audirvana/*.pcm`), opens the HTTP connection manually, and wraps it in a custom `AVIOContext` whose AVClass tree exposes no `mime_type` option. The demuxer's `av_opt_get(pb, "mime_type", AV_OPT_SEARCH_CHILDREN)` then returns NULL, the strict RFC 2586 check is skipped, and the demuxer falls through to the supplied 44100Hz/stereo defaults (RFC 3551 fallback). Channel layout is set via both `ch_layout=stereo` (FFmpeg ≥ 6.x) and the deprecated `channels=2` (older builds) since the PCM raw demuxer's default is "mono", which would otherwise cause stereo radio streams to play at half-speed. Also adds the `pcm_s16be` (and matching `pcm_s24be`/`pcm_s32be`) raw PCM demuxers to both FFmpeg build configurations in `install.sh`, since they were absent from the minimal build. Strictly scoped — has no effect on mp3/aac/ogg/flac internet radio (which already worked) or any other Audirvana flow (Qobuz/Tidal proxy, local files). **Users who built FFmpeg via `install.sh` need to recompile FFmpeg** to enable Audirvana raw PCM radio support. (Reported by grajaw)

---

## [2.2.3] - 2026-04-18

### Added
- **Web UI Stop button**: Added a Stop button alongside the existing Save & Restart and Restart Only buttons. Useful for users running DirettaRendererUPnP on their own Linux distributions to stop the service directly from the web UI — e.g., to release the Diretta target for another player or before maintenance. Includes a confirmation dialog.

### Fixed
- **CPU affinity: main and log drain threads not pinned**: When `--cpu-other` was set, the main thread and the log drain thread were not pinned to the specified core, allowing them to migrate to cores 0/1 and interfere with audio isolation. Now both are pinned to `cpuOther` alongside the other non-critical threads. (Reported by progman)

### Changed
- **Build system optimization** (PR #65 by sheviks): LDFLAGS now propagate `-O` and `-march` flags to the linker when LTO is enabled, ensuring whole-program analysis uses architecture-specific optimizations (AVX2/AVX-512/Zen4/NEON) instead of falling back to generic instructions. Also forces `lld` as the linker with Clang (`-fuse-ld=lld`) and unifies all C++ files to `-O3` (was `-O2`, while C files were already `-O3`). Applied to both the main binary and the FFmpeg minimal build in `install.sh`.

---

## [2.2.2] - 2026-04-11

### Added
- **Clang + LTO build support** (PR #64 by sheviks): The Makefile and `install.sh` now support building with Clang and Link-Time Optimization as an alternative to the default GCC build. Usage: `env LLVM=1 ./install.sh` or `make LLVM=1`. Clang+LTO may offer different performance and sound characteristics for users who compile from source. GCC remains the default.

### Fixed
- **32-bit 768kHz playlist advancement**: Streams served without Content-Length (e.g., slim2UPnP for high-rate PCM) would return `AVERROR(EIO)` at end-of-track instead of `AVERROR_EOF` because FFmpeg expected `UINT64_MAX` bytes but the stream closed mid-chunk. This prevented the playlist from advancing to the next track. Fix: if EIO occurs after successfully reading data (pos > 0), treat it as normal EOF. (Reported by abase)
- **Typo `clag++` → `clang++` in install.sh** (follow-up to PR #64): Small typo in the Clang support code that would have caused FFmpeg's configure step to fail with "compiler not found" when building with `LLVM=1`.

---

## [2.2.1] - 2026-04-11

### Changed
- **Larger PCM buffer for CDN resilience**: Increased remote streaming buffer to absorb Qobuz/Tidal CDN hiccups that affect most Diretta users. `PCM_REMOTE_BUFFER_SECONDS` raised from 1.0s to 3.0s (triple the buffer for CDN glitches), `PCM_REMOTE_PREFILL_MS` from 150ms to 500ms (larger initial buffer before playback). Added adaptive `REBUFFER_THRESHOLD_REMOTE_PCT` at 50% (vs 20% for local) — requires more data before resuming after an underrun to avoid stuttering cycles. For a 44.1/16/2 stream: buffer goes from 520KB to 1.5MB (3 seconds of audio), rebuffer threshold from ~200ms to ~1.5 seconds.

### Fixed
- **FFmpeg version detection in install.sh** (PR #63 by sheviks): The regex for detecting FFmpeg runtime version didn't handle the optional `n` prefix used by git-tagged builds (`ffmpeg version n8.1`), causing ABI compatibility checks to fail. Also added support for the new `version_major.h` header file introduced in recent FFmpeg releases, where major version macros were moved from `version.h` to a dedicated header. The script now searches both header variants for compatibility with legacy and modern FFmpeg installations.

---

## [2.2.0] - 2026-04-09

### Added
- **CPU affinity for audio thread isolation** (`--cpu-audio`, `--cpu-other`): Pin the Diretta worker thread and other threads (decode, UPnP, position) to dedicated CPU cores for reduced jitter and improved audio quality. When `--cpu-audio` is set, the SDK OCCUPIED flag is automatically enabled for hardware-level CPU pinning. Configurable via CLI, config file (`CPU_AUDIO`, `CPU_OTHER`), and web UI. Default: no pinning (current behavior preserved). (Requested by Daniel/Koala887)

### Fixed
- **Buffer underrun on long tracks from local UPnP sources**: FFmpeg HTTP buffer was 32KB with 10s timeout for local servers (slim2UPnP, JPLAY, etc.), causing underruns and premature track cutoff on long tracks (40+ minutes) when relaying Qobuz/Tidal streams. Now uses 256KB buffer and 30s timeout for all local servers. (Reported by Hoorna/Alfred, Dominique)
- **AIFF playback failure**: Added `aiff` demuxer and big-endian PCM decoders (`pcm_s16be`, `pcm_s24be`, `pcm_s32be`) to FFmpeg build configuration. Users who compiled FFmpeg via `install.sh` need to recompile for AIFF support. (Reported by Pascal)
- **CPU affinity core validation**: `--cpu-audio` and `--cpu-other` are now validated against the actual number of CPU cores on the system. Invalid core numbers are rejected with a warning and reset to no pinning. Also warns if both options are set to the same core (no isolation). (Suggested by Hoorna/Alfred)
- **Diretta worker thread not pinned to cpuAudio core**: The SDK's OCCUPIED mode with `cpuMain` doesn't reliably pin the worker thread on all platforms (confirmed on RPi 4). Now explicitly pins the worker thread via `pthread_setaffinity_np` in `startSyncWorker()`, in addition to the SDK parameter. (Reported by Hoorna/Alfred)
- **DSF files fail to play with MinimServer transcoding**: When MinimServer transcodes DSF to WAV (e.g., `stream.transcode=dsf:wav24;176`), the URL contains `.dsf` in the source path but ends with `.wav`. The format hint incorrectly forced FFmpeg's DSF demuxer on WAV data. Now checks only the last URL component's extension. (Reported by lithiumnk)

---

## [2.1.10] - 2026-04-06

### Fixed
- **AIFF playback failure** (`Invalid data found when processing input`): FFmpeg was compiled without the AIFF demuxer and big-endian PCM decoders. Added `aiff` demuxer and `pcm_s16be`, `pcm_s24be`, `pcm_s32be` decoders to both FFmpeg build configurations in `install.sh`. Users who compiled FFmpeg via `install.sh` (minimal configuration) need to recompile FFmpeg to enable AIFF support. (Reported by Pascal)

---

## [2.1.10] - 2026-04-06

### Changed
- **Config variable names aligned with CLI** (requested by Filippo/GentooPlayer): `RENDERER_NAME` → `NAME`, `NETWORK_INTERFACE` → `INTERFACE`, `MTU_OVERRIDE` → `MTU`. Enables simple automatic mapping (`KEY` → `--key`) for downstream integrations. Old names are still supported as fallback for backward compatibility.

---

## [2.1.9] - 2026-04-01

### Fixed
- **Cannot restart track from beginning while playing**: When a control point sends SetAVTransportURI with the same URI as the current track (to restart from beginning), the renderer incorrectly skipped the auto-stop ("Same URI already active") and then ignored the Play ("Already playing"). The track continued playing instead of restarting. Removed the same-URI shortcut — SetAVTransportURI now always performs auto-stop, allowing the track to reopen from the beginning.

---

## [2.1.8] - 2026-03-31

### Added
- **Minimal UPnP mode** (`--minimal-upnp`): Disables position thread polling and UPnP event notifications (LastChange NOTIFY) for reduced CPU overhead during playback. Improves audio quality (lower noise floor, more analog sound) by eliminating CPU wakeups during streaming. Recommended for JPlay iOS, LMS via slim2UPnP (fixes position bar drift), and Roon. Gapless playback, Play/Stop/Pause, and all audio functionality remain fully operational.

---

## [2.1.7] - 2026-03-29

### Fixed
- **UAPP GetPositionInfo response rejected by Cling parser**: The AVTransport SCPD declared only 5 output arguments for `GetPositionInfo` (Track, TrackDuration, TrackMetaData, TrackURI, RelTime) but the SOAP response returned 8 (including AbsTime, RelCount, AbsCount). Cling validates SOAP responses against the SCPD and silently rejects responses with undeclared arguments — causing UAPP to ignore position data entirely. Added the 3 missing arguments and their corresponding state variables (AbsoluteTimePosition, RelativeCounterPosition, AbsoluteCounterPosition) to the AVTransport SCPD.

---

## [2.1.6] - 2026-03-29

### Fixed
- **Service startup crash with IP-based NETWORK_INTERFACE**: `start-renderer.sh` passed `--bind-ip` when `NETWORK_INTERFACE` was an IP address (e.g., `192.168.1.32`), but the executable only accepts `--interface`. This caused `Unknown option: --bind-ip` and service failure on restart (reported by Pascal). `--interface` accepts both interface names and IP addresses via libupnp's `UpnpInit2`.

- **UAPP progress bar stuck**: The `Play` SOAP action handler executed the track-opening callback synchronously (FFmpeg init, DirettaSync open) before sending the HTTP 200 response, causing ~320ms latency. UAPP has a short internal timeout on PlayResponse and won't start its progress timer if the response is too slow. Fix: `onPlay` callback is now launched asynchronously so the HTTP 200 is returned immediately (< 50ms). Other control points (mConnect, BubbleUPnP, Audirvana) are unaffected.

---

## [2.1.5] - 2026-03-27

### Fixed

- **Silence on 16-bit and 24-bit content with some DACs**: `configureSinkPCM()` always tried 32-bit negotiation first, regardless of the source bit depth. DACs that report 32-bit support but are physically limited to 24-bit would produce silence or noise for 16-bit and 24-bit content. Now only offers 32-bit when the source is actually 32-bit. (Reported by PatrickW, matching fix from slim2diretta v1.2.2)

- **Worker thread join timeout in startSyncWorker**: Last remaining bare `m_workerThread.join()` in `startSyncWorker()` could block indefinitely if the SDK worker was unresponsive during format transitions. Now uses `joinWorkerWithTimeout(1000ms)` matching all other join sites. (Matching fix from slim2diretta v1.2.4, reported by Jeep972)

- **Extended stabilization on first Diretta target connect**: Added longer stabilization delay on initial SDK connection to prevent audio glitches at startup.

- **First-play glitch (~5s silence)**: Pre-connect Diretta pipeline at startup with default format (44100/24/2 PCM). The first real play now uses quick resume instead of cold connect, eliminating the silence gap reported with LMS (via slim2UPnP) and Roon.

- **White noise after track change with Audirvana** (by herisson-88): Anticipated preload opened a second AudioDecoder in parallel, causing FFmpeg to read up to 5MB (`probesize` default) from Audirvana's HTTP server concurrently with the active stream. Audirvana's embedded server doesn't handle concurrent reads well, corrupting the active stream data → permanent white noise ~4 seconds after track change. Fix: limit `probesize` to 32KB and `max_analyze_duration` to 0 for local servers. (PR #61)

- **UAPP position tracking still broken after v2.1.1 namespace fix**: The `u:` namespace prefix fix allowed UAPP's strict Cling parser to read the SOAP response envelope, but it then crashed parsing the time values. `RelTime`/`AbsTime` contained milliseconds (`00:00:01.407`) which strict parsers don't support. Now uses `HH:MM:SS` format without fractional seconds.

---

## [2.1.4] - 2026-03-16

### Fixed

- **Audirvana link-local stream misdetected as remote**: Audirvana Studio on some setups uses link-local addresses (`169.254.x.x`) for its HTTP audio server. These were not recognized as local servers, causing DirettaRendererUPnP to enable HTTP reconnection options (`reconnect=1`, `reconnect_streamed=1`) and larger remote buffers. Audirvana's local HTTP server doesn't support these options, leading to playback interruptions, white noise, and track advancement failures.

- **UPnP server startup failure on boot**: On systems without systemd network-online dependency (e.g., GentooPlayer with OpenRC), `UpnpInit2` could fail if the network interface wasn't ready yet. The UPnP initialization now retries every 2 seconds (with status logged every 5 seconds) until the network is available, matching the resilient target discovery behavior.

---

## [2.1.3] - 2026-03-15

### Fixed

- **Target retry loop not working**: v2.1.2 introduced resilient target discovery, but `DirettaRenderer::start()` had a pre-check (`verifyTargetAvailable()`) that exited immediately before the retry loop was reached. The retry now works as intended.

---

## [2.1.2] - 2026-03-15

### Added

- **Resilient target discovery**: When the Diretta target is not available at startup, the renderer now retries every 2 seconds (with status logged every 5 seconds) instead of exiting immediately. This is especially important on systems without systemd auto-restart (e.g., GentooPlayer with OpenRC). (Suggested by Filippo/GentooPlayer)

---

## [2.1.1] - 2026-03-10

### Fixed

- **UAPP (USB Audio Player Pro) SOAP response compatibility**: Added `u:` namespace prefix on SOAP action response root elements to match the format produced by libupnp's `UpnpMakeActionResponse`. Strict XML parsers like Cling (used by UAPP on Android) silently rejected our responses, causing GetPositionInfo callbacks to never fire — UAPP couldn't track position or advance to the next track. Lenient parsers (Audirvana, BubbleUPnP, mconnect) were unaffected.

- **Audirvana Studio format change crash**: Fixed race condition during rapid PCM format transitions (rate/bitdepth changes) that could cause crashes or hangs. Three interrelated fixes:
  - Timed worker thread join (1s timeout) prevents indefinite blocking when SDK is unresponsive
  - Lifecycle mutex (`m_lifecycleMutex`) prevents concurrent `open()`/`stopPlayback()`/`close()` calls from corrupting DirettaSync state
  - Interruptible `open()` via abort flag — when a stop is requested during a format transition, `open()` aborts early instead of completing a stale format change

- **High sample rate buffer underruns (>192kHz)**: Adaptive buffer sizing for sample rates above 192kHz (352.8kHz, 384kHz, 768kHz, 1536kHz). Source streams at ~1x real-time at these rates, leaving no margin with the previous 0.5s ring buffer. New behavior:
  - Ring buffer: 0.5s → 2.0s for rates >192kHz (takes precedence over remote 1.0s)
  - SDK prefill: 1000ms for rates >192kHz (vs 80-150ms)
  - MAX_BUFFER raised to 32MB (accommodates 1536kHz/32bit/2ch @ 2s)
  - No change for rates ≤192kHz (identical behavior to v2.1.0)

### Added

- **Build capabilities log at startup**: Displays architecture (x86_64/aarch64/arm) and SIMD support (AVX2/NEON/scalar) for easier remote diagnostics

---

## [2.1.0] - 2026-03-06

### ✨ New Features

**Web Configuration UI (diretta-webui):**
- Browser-based settings interface — no SSH needed to configure the renderer
- Accessible at `http://<ip>:8080` via a lightweight Python HTTP server
- Edit all renderer settings: target, port, gapless, verbose, network interface
- Advanced Diretta SDK settings: thread-mode, transfer-mode, cycle-time, info-cycle, target-profile-limit, MTU
- Save & Restart: applies settings and restarts the systemd service in one click
- Zero dependencies beyond Python 3 (stdlib only)
- Separate systemd service (`diretta-renderer-webui.service`) — transparent for audio quality
- Profile-based architecture: reusable for other Diretta projects (slim2diretta)
- Installable via `install.sh` option 6 or `./install.sh --webui`

**Configurable Process Priority (Nice/IOScheduling/SCHED_FIFO):**
- Process priority settings (`NICE_LEVEL`, `IO_SCHED_CLASS`, `IO_SCHED_PRIORITY`, `RT_PRIORITY`) now configurable via `/etc/default/diretta-renderer`
- `RT_PRIORITY` (1-99): SCHED_FIFO real-time priority for the audio worker thread (default: 50, was hardcoded)
- `--rt-priority <1-99>` CLI argument for direct control
- Removed hardcoded `Nice=-10` and `IOSchedulingClass=realtime` from the systemd service file
- Priority is applied by `start-renderer.sh` wrapper script via `nice` and `ionice` commands
- Adjustable through the web UI under the "Process Priority" group
- Defaults unchanged: nice -10, realtime I/O class, I/O priority 0, RT priority 50
- Same feature added to slim2diretta with `start-slim2diretta.sh` wrapper script

**Advanced Diretta SDK Settings Exposed via CLI:**
- `--thread-mode <mode>`: SDK thread mode bitmask (CRITICAL, NOSHORTSLEEP, SOCKETNOBLOCK, OCCUPIED, etc.)
- `--cycle-time <us>`: Max packet transmission cycle time in microseconds (disables auto-calculation)
- `--cycle-min-time <us>`: Min cycle time in microseconds (random mode only)
- `--info-cycle <us>`: Info packet cycle time (default: 100000µs = 100ms)
- `--transfer-mode <mode>`: Transfer mode (auto, varmax, varauto, fixauto, random)
- `--target-profile-limit <us>`: Target profile limit time (0=SelfProfile (stable), default: 0, >0=TargetProfile with auto-adaptation (experimental))
- `--mtu <bytes>`: MTU override (skip auto-detection)
- These options were available in v1.3.3 and have been reintroduced with the new DirettaSync architecture
- TargetProfile mode uses SDK `getProfileMaker()` for target-adaptive transmission profiles
- Refactored SDK `open()` calls into a single `openSDK()` helper to eliminate code duplication

**Configuration File Moved to `/etc/default/diretta-renderer`:**
- Config file relocated from `/opt/diretta-renderer-upnp/diretta-renderer.conf` to `/etc/default/diretta-renderer`
- Follows standard Linux convention (`/etc/default/` for service configuration)
- Fixes `Read-only file system` error on machines with read-only `/opt` partition
- Existing installations are automatically migrated: old config backed up, settings preserved
- Web UI can now save settings on all system configurations

**Automatic Configuration Migration on Upgrade:**
- When upgrading, `install.sh` automatically migrates settings from old location to `/etc/default/diretta-renderer`
- Old config is backed up as `diretta-renderer.conf.bak`
- User settings (TARGET, PORT, NETWORK_INTERFACE, etc.) are preserved and applied to the new file
- New options (SDK settings) appear with their default values, ready to customize
- Obsolete settings (e.g., `DROP_USER` from v2.0.5) are detected and reported

### 🐛 Bug Fixes

**UAPP (USB Audio Player Pro) Position Tracking Compatibility:**
- GetPositionInfo now returns real-time position with sub-second precision (`HH:MM:SS.FFF`)
- Previously returned `00:00:00` on first poll because position thread (1s update interval) hadn't updated yet
- UAPP polls only once and stopped tracking position when it received `00:00:00`
- Position is now computed directly from AudioEngine via callback, bypassing the cached value

**Audirvana Gapless Track Replay Fix (PR #60 by herisson-88):**
- Fixed race condition in `onSetURI` where split mutex lock allowed `onPlay` to read stale URI between auto-stop and URI update — Audirvana sends commands on separate HTTP connections, triggering the race consistently
- Rewrote `preloadNextTrack()` with thread-safe capture-validate-commit pattern: snapshot URI under lock, open decoder without lock, revalidate before commit
- Added stale preload detection: discards decoder when `m_nextURI` changes during loading
- Rejects same-URI `SetNextAVTransportURI` (Audirvana quirk that caused previous track replay)
- Added `onPlay` already-playing guard per UPnP AVTransport spec
- Syncs `DirettaRenderer::m_currentURI` during gapless transitions via `trackChangeCallback`

**Stop Action Uses stopPlayback() Instead of close() (fix by herisson-88):**
- Changed UPnP Stop handler from `close()` to `stopPlayback(false)` in DirettaSync
- Keeps SDK connection open for faster "quick resume" path on next Play
- Prevents intermittent white noise on hi-res track transitions caused by target (e.g., Holo Red) failing to resync after SDK reopen

**Auto-Detect libupnp Include Path:**
- Makefile now uses `pkg-config --cflags libupnp` to detect the correct include path
- Falls back to standard path detection if pkg-config is not available
- Fixes compilation on systems where libupnp headers are in non-standard locations (e.g., GentooPlayer on RPi4)

### 🗑️ Removed

**Privilege Drop (`--user` / `DROP_USER`) Removed:**
- Removed `--user` / `-u` command-line option and `DROP_USER` configuration setting
- Removed `PrivilegeDrop.h` module
- All users run dedicated audio machines where privilege isolation provides no benefit
- Running as root guarantees SCHED_FIFO real-time priority on worker threads — a bug in capability inheritance caused worker threads to lose SCHED_FIFO when dropping to an unprivileged user, resulting in degraded audio quality
- Systemd service simplified: removed `CAP_SETUID`/`CAP_SETGID` from `AmbientCapabilities` and `CapabilityBoundingSet`

---

## [2.0.4] - 2026-02-24

### ✨ New Features

**Centralized Log Level System:**
- New `LogLevel.h` header with 4 levels: ERROR, WARN, INFO, DEBUG
- `--quiet` (`-q`) option: show only warnings and errors (WARN level)
- `--verbose` continues to work as before (DEBUG level)
- Default level (INFO) produces the same output as v2.0.3
- All source files migrated from per-file `DEBUG_LOG` macros to unified `LOG_DEBUG`/`LOG_INFO`/`LOG_WARN`/`LOG_ERROR`
- `NOLOG` builds now only disable SDK internal logging (`DIRETTA_LOG`); application `LOG_*` macros remain active with runtime level control, so `--verbose` and `--quiet` work correctly in production builds

**Runtime Statistics via SIGUSR1:**
- Send `kill -USR1 <pid>` to dump live statistics to stdout
- Shows: playback state, current format, buffer fill level, MTU, stream/push/underrun counters
- Useful for monitoring production systems via systemd journal

**MS Mode Negotiation Logging (feature request by Alfred):**
- Verbose log now shows the MS mode negotiated with the Diretta Target
- From second track onwards: supported modes, requested mode, and negotiated mode
- First track: clear message that MS info becomes available after first connection
- Uses "negotiated" wording to clarify the mode is inferred from AUTO algorithm + target capabilities

**Rebuffering on Underrun (streaming resilience):**
- When the ring buffer empties during a network stall (e.g., Tidal/Qobuz streaming), small data bursts were immediately consumed, creating a rapid silence/audio alternation ("CD skip" effect)
- Now enters rebuffering mode on underrun: holds silence until the buffer refills to 20%
- Result: clean silence gap followed by smooth playback resumption instead of stuttering
- Rebuffering events logged at WARN level, visible in all builds (including `NOLOG=1` production builds and `--quiet` mode)

### ⚡ Performance

**Zero-Allocation Streaming Detection:**
- Replaced `std::string` + `std::transform` with POSIX `strcasestr()` for Qobuz/Tidal URL detection
- Eliminates heap allocation on every `openSource()` call

### 🐛 Bug Fixes

**FFmpeg DSD Streaming Error Handling:**
- Added handling for `AVERROR(ETIMEDOUT)`, `AVERROR(ECONNRESET)`, and `AVERROR_EXIT` in DSD read loop
- Generic fallback with `av_strerror()` for unexpected error codes
- Prevents silent hangs on network interruptions during DSD streaming

**Atomic Ordering Fix in RingAccessGuard:**
- Changed `fetch_add` from `memory_order_acquire` to `memory_order_acq_rel`
- Ensures the increment is visible to the reconfiguration thread on all architectures (ARM64)

**Stop Action Log Noise Reduction:**
- Redundant stop requests from control points now log at DEBUG level instead of INFO
- Actual stop actions still show a clear banner at INFO level
- Reduces log clutter when control points send multiple Stop actions (normal UPnP behavior)

### 🔧 Build & Configuration

**Production Build in install.sh:**
- `install.sh` now builds with `NOLOG=1` by default (disables SDK internal logging)
- Application-level logging (`--verbose`/`--quiet`) remains fully functional

**Updated systemd Configuration:**
- `diretta-renderer.conf`: documented `--quiet` option alongside `--verbose`
- `start-renderer.sh`: updated comments for log verbosity options

**Privilege Drop (`--user`):**
- New `--user, -u <name>` option to drop root privileges after network initialization
- Uses Linux-native `prctl(PR_SET_KEEPCAPS)` + `capset()` syscall — no libcap dependency
- Retains `CAP_NET_RAW`, `CAP_NET_ADMIN`, `CAP_SYS_NICE` capabilities after dropping to unprivileged user
- Non-fatal fallback: if `capset()` fails, logs a warning and continues with reduced capabilities

**Systemd Hardening:**
- 20+ security directives added to `diretta-renderer.service`
- Filesystem isolation: `ProtectSystem=strict`, `ProtectHome=true`, `PrivateTmp=true`
- Kernel protection: `ProtectKernelTunables`, `ProtectKernelModules`, `ProtectKernelLogs`
- Syscall filtering: blocks `@mount`, `@keyring`, `@debug`, `@module`, `@swap`, `@reboot`, `@obsolete`
- Dedicated `diretta` system user created by `install-systemd.sh`
- `CapabilityBoundingSet` limits to `CAP_NET_RAW CAP_NET_ADMIN CAP_SYS_NICE`

### 🏗️ ARM Architecture

**ARM NEON SIMD Format Conversions:**
- Hand-optimized NEON intrinsics for all PCM and DSD format conversions on ARM64
- PCM: `convert24BitPacked` (LSB/MSB), `convert16To32` using `vzip`/`vshrn`/`vmovn` intrinsics
- DSD: all 4 conversion modes (Passthrough, BitReverse, ByteSwap, BitReverseSwap) using `vzip1q_u32`/`vzip2q_u32` interleaving
- Bit reversal via `vqtbl1q_u8` LUT-based nibble swap, byte swap via `vrev32q_u8`
- Automatic detection via `DIRETTA_HAS_NEON` macro (`__aarch64__` + `__ARM_NEON`)
- Fallback to scalar code when NEON is not available

### 🧪 Testing

**Unit Test Suite (20 tests):**
- Comprehensive test suite for `DirettaRingBuffer` format conversions
- 3 memory infrastructure tests (memcpy correctness, timing variance, buffer alignment)
- 6 PCM conversion tests (24-bit pack LSB/MSB, 16→32, 16→24, single-sample edge cases)
- 5 DSD conversion tests (all 4 modes + small input scalar path)
- 4 ring buffer tests (wraparound, power-of-2 sizing, full buffer, empty pop)
- 2 integration tests (push24BitPacked→pop, pushDSDPlanarOptimized→pop)
- Run with `make test` — zero external dependencies

---

## [2.0.3] - 2026-02-15

### 🐛 Bug Fixes

**UPnP Event Deduplication (Audirvana compatibility):**
- Removed duplicate GENA events that caused progress bar hiccups on Audirvana
- Each UPnP action (Play, Pause, Stop, SetNextAVTransportURI) now sends exactly one `LastChange` event
- Root cause: action handlers called `sendAVTransportEvent()` redundantly — the DirettaRenderer callbacks already send the event via `notifyStateChange()`
- **Play**: Fixed by **herisson-88** ([PR #53](https://github.com/cometdom/DirettaRendererUPnP/pull/53))
- **SetAVTransportURI**: Removed duplicate `STOPPED` event during track-to-track transitions (auto-stop callback already sends it)
- **SetNextAVTransportURI**: Removed spurious event that triggered re-synchronization during gapless queueing
- **Pause**: Removed duplicate `PAUSED_PLAYBACK` event
- **Stop**: Removed duplicate `STOPPED` event
- Fixes progress bar stuttering/jumping in Audirvana and other control points that react to duplicate state notifications

**Format Change Preload Guard (squeeze2UPnP/LMS fix):**
- Prevented repeated preloading of the same next track during format changes (e.g., bit depth or sample rate change between tracks)
- The anticipated preload (from `SetNextAVTransportURI`) and EOF preload were not coordinated: when a format change was detected, the EOF path would re-open the same URL 2-3 additional times
- Added `m_formatChangePending` flag to skip redundant preloads once a format change transition is already scheduled
- Reduces unnecessary HTTP connections, especially beneficial for squeeze2UPnP/LMS setups that use ephemeral ports per track

**Adaptive Buffer for Remote Streaming (Qobuz/Tidal):**
- Ring buffer now adapts based on source type: 1.0s for internet streaming vs 0.5s for local playback
- Prefill increased to 150ms for remote sources (vs 80ms local) to absorb network latency
- Source type detection (local/remote) propagated from AudioEngine to DirettaSync via `isRemoteStream` flag
- Reduces underruns caused by CDN reconnections (e.g., Akamai dropping HTTP connections mid-stream)

**libupnp Callback Compatibility:**
- Fixed compilation error with libupnp <= 1.14.25 where `Upnp_FunPtr` Event parameter is `void*` instead of `const void*` (changed in 1.14.26)
- Compile-time detection of the callback signature using C++17 template type deduction
- Builds correctly with all libupnp 1.14.x versions without manual configuration

**Crash on Startup Failure (verbose mode):**
- Fixed `std::terminate()` crash when renderer fails to start with `--verbose` enabled
- Root cause: async log drain thread was not joined before `return 1`, causing `std::thread::~thread()` to call `std::terminate()` on a joinable thread
- Extracted cleanup into `shutdownAsyncLogging()` called at all exit paths (start failure, exception, signal handler, normal exit)
- Observed in the wild: `UpnpInit2 failed: -203` at boot → crash → systemd auto-restart

### ✅ Compatibility

**Audirvana (macOS/Windows):**
- Full compatibility confirmed with gapless PCM and DSD playback
- The "Universal Gapless" option in Audirvana is **no longer needed** and should be disabled
- DirettaRendererUPnP handles gapless transitions natively via `SetNextAVTransportURI`

---

## [2.0.2] - 2026-02-09

### ✨ New Features

**DSDIFF/DFF Native Playback (Audirvana DSD support):**
- Built-in DSDIFF container parser - FFmpeg has no DSDIFF demuxer, so DFF files were completely unplayable
- Uses FFmpeg's `avio` for HTTP I/O while parsing the DSDIFF container manually
- Parses FRM8 header, PROP chunk (sample rate, channels, compression type), and DSD data chunk
- Supports uncompressed DSD (rejects DST-compressed DSDIFF)
- Byte de-interleaves DFF data (L R L R...) to planar format ([all L][all R]) expected by the ring buffer
- DFF data stays MSB-first; DirettaRingBuffer handles bit conversion for the target
- Enables native DSD playback from Audirvana, which converts DSF files to DFF when streaming via UPnP
- Tested with DSD64 from Audirvana

**UPnP Event Notifications (progress bar fix):**
- Implemented proper UPnP GENA eventing with `UpnpNotify()` and `LastChange` XML
- Control points (Audirvana, BubbleUPnP, mConnect) now receive real-time notifications for:
  - Transport state changes (PLAYING, STOPPED, PAUSED)
  - Track changes (URI, duration, metadata)
  - Position updates
- Implemented `UpnpAcceptSubscription()` to send initial state on new subscriptions
- XML-escaped metadata values to prevent malformed events
- Fixes progress bar not updating on track transitions in control points

### ⚡ Performance

**Anticipated Gapless Preload (3-tier architecture fix):**
- HTTP connection for the next track now opens immediately when `SetNextAVTransportURI` is received
- Previously, the connection opened at EOF, causing buffer underruns (~0.2%) during the HTTP handshake
- Preload runs in a background thread while the current track plays, giving several seconds of headroom
- Fixes audio glitches during gapless transitions, especially on 3-tier Diretta setups (Host + Target on separate devices)
- Thanks to the user who reported this issue with Pi-5 Host/Target configuration

**Atomic Gapless Transition (Audirvana UI fix attempt):**
- Added `notifyGaplessTransition()` for atomic track data update + event sending
- Epoch counter prevents position thread from overwriting fresh track data with stale values
- Addresses race condition between 1-second position polling and track change callback

### 🐛 Bug Fixes

**Local vs Remote Server HTTP Options:**
- Detect local servers (192.168.x, 10.x, 172.x, localhost) and use simplified HTTP options
- Remote servers (Qobuz, Tidal) keep full reconnection/persistent options
- Fixes connection issues with local UPnP servers (Audirvana, JRiver) that don't support advanced HTTP features

**Streaming Proxy Detection (Qobuz/Tidal via local UPnP servers):**
- When a control point (e.g. Audirvana) proxies Qobuz/Tidal streams, the URL has a local IP (192.168.x.x) but the content comes from a remote streaming service
- The local/remote server detection now checks for streaming service names in the URL (case-insensitive)
- Proxied streams correctly use robust HTTP options (reconnect, http_persistent, ignore_eof) instead of simple local options
- Fixes potential connection drops when streaming Qobuz/Tidal through Audirvana or similar proxying control points
- Contributed by **herisson-88** ([PR #51](https://github.com/cometdom/DirettaRendererUPnP/pull/51))

**Premature Track Stop During Playlist Transitions:**
- Position reported to control points was ahead of DAC output by ~300ms (decoded vs played samples)
- Integer truncation caused `RelTime >= TrackDuration` before the track actually finished
- Some control points (mConnect) sent STOP prematurely, cutting audio on ~20% of transitions
- Fix: cap reported position to `duration - 1` while PLAYING; track end is signaled via `TransportState=STOPPED`
- Contributed by **herisson-88** ([PR #52](https://github.com/cometdom/DirettaRendererUPnP/pull/52))

**Ring Buffer Drain on Natural Track End:**
- `stopPlayback(true)` discarded ~75-150ms of buffered audio at end of track
- Now waits for ring buffer to drain below 1% before stopping (poll every 5ms, 2s timeout)
- Uses `stopPlayback(false)` for clean silence tail to DAC
- Contributed by **herisson-88** ([PR #52](https://github.com/cometdom/DirettaRendererUPnP/pull/52))

**Streaming Buffer Size for Remote Servers:**
- Increased FFmpeg HTTP buffer from 32KB to 512KB for remote streams (Qobuz, Tidal)
- Absorbs network jitter that caused intermittent micro-dropouts during streaming
- Local server buffer unchanged at 32KB (LAN is reliable)

---

## [2.0.1] - 2026-01-28

### 🐛 Bug Fixes

**24-bit Audio White Noise Fix (TEAC UD-701N and similar DACs):**
- Fixed white noise when playing 24-bit audio on DACs that only support 24-bit (not 32-bit)
- Root cause: S24 alignment hint was incorrectly set to LSB-aligned instead of MSB-aligned
- FFmpeg decodes 24-bit content into S32 format where audio data is in the upper 24 bits
- The v2.0.0 ring buffer extracted the wrong bytes (lower 24 bits including padding)
- Now correctly extracts bytes 1-3 (MSB-aligned) instead of bytes 0-2 (LSB-aligned)
- Affected: x86/x64 platforms with 24-bit-only DACs (ARM64 had a workaround)
- Thanks to the user who reported this issue with the TEAC UD-701N

---

## [2.0.0] - 2026-01-28

### 🚀 Complete Architecture Rewrite

Version 2.0.0 is a **complete rewrite** of DirettaRendererUPnP focused on low-latency and jitter reduction. It uses the Diretta SDK (by **Yu Harada**) at a lower level (`DIRETTA::Sync` instead of `DIRETTA::SyncBuffer`) for finer timing control, with core Diretta integration code contributed by **SwissMountainsBear** (ported from his MPD Diretta Output Plugin), and incorporating advanced optimizations from **leeeanh**.

**SDK Changes:**
- Inherits `DIRETTA::Sync` directly (pull model with `getNewStream()` callback)
- Requires SDK version 148 with application-managed memory
- Full control over buffer timing and format transitions

### ⚡ Performance Improvements

| Metric | v1.x | v2.0 | Improvement |
|--------|------|------|-------------|
| PCM buffer latency | ~1000ms | ~300ms | **70% reduction** |
| Time to first audio | ~50ms | ~30ms | **40% faster** |
| Jitter (DSD flow control) | ±2.5ms | ±50µs | **50× reduction** |
| Ring buffer operations | 10-20 cycles | 1 cycle | **10-20× faster** |
| 24-bit conversion | ~1 sample/cycle | ~8 samples/cycle | **8× faster** |
| DSD interleave | ~1 byte/cycle | ~32 bytes/cycle | **32× faster** |

**Key Optimizations:**
- Lock-free SPSC ring buffer with power-of-2 bitmask modulo
- Cache-line separated atomics (`alignas(64)`) to eliminate false sharing
- AVX2 SIMD format conversions (24-bit pack, 16→32 upsample, DSD interleave)
- Zero heap allocations in audio hot path (pre-allocated buffers)
- Condition variable flow control (500µs timeout vs 5ms blocking sleep)
- Worker thread SCHED_FIFO priority 50 for reduced scheduling jitter
- Generation counter caching (1 atomic load vs 5-6 per call)

### ✨ New Features

**PCM Bypass Mode:**
- Direct path for bit-perfect playback when formats match exactly
- Skips SwrContext for zero-processing audio path
- Log message: `[AudioDecoder] PCM BYPASS enabled - bit-perfect path`

**DSD Conversion Specialization:**
- 4 specialized functions selected at track open (no per-iteration branches):
  - `Passthrough` - Just interleave (fastest)
  - `BitReverseOnly` - Apply bit reversal
  - `ByteSwapOnly` - Endianness conversion
  - `BitReverseAndSwap` - Both operations

**Timestamped Logging:**
- All console output now includes `[HH:MM:SS.mmm]` timestamps
- Easier log analysis for diagnosing timing issues

**Enhanced Target Listing:**
- `--list-targets` shows output name, port numbers, SDK version, product ID

**Production Build:**
- `make NOLOG=1` completely removes all logging code for zero overhead

### 🐛 Bug Fixes

**High Sample Rate Stuttering Fix:**
- Fixed stuttering at >96kHz (192kHz, 352.8kHz, 384kHz)
- Root cause: `bytesPerBuffer` vs SDK cycle time mismatch (~4% data deficit)
- Solution: Synchronized buffer sizing with `DirettaCycleCalculator`

**MTU Overhead Fix (thanks to Hoorna):**
- Fixed stuttering on networks with MTU 1500 (standard Ethernet)
- Root cause: SDK's `m_effectiveMTU` already accounts for IP/UDP headers
- Original OVERHEAD=24 was too high, causing unnecessarily small packets
- Solution: Changed OVERHEAD from 24 to 3 (Diretta protocol overhead only)
- Tested: OVERHEAD=3 works at MTU 1500, OVERHEAD=2 causes stuttering

**16-bit Audio Segfault Fix (thanks to SwissMountainsBear):**
- Fixed crash when playing 16-bit audio on 24-bit-only sinks
- Root cause: Missing conversion path for 16-bit input to 24-bit sink
- Code calculated bytesPerFrame using sink's 3 bytes but input only had 2 bytes
- Solution: Added `push16To24()` and `convert16To24()` conversion functions

**AVX2 Detection Fix:**
- Fixed crash on older CPUs without AVX2 (Sandy Bridge, Ivy Bridge)
- Root cause: Code assumed all x86/x64 CPUs have AVX2
- Solution: Use compiler-defined `__AVX2__` macro for proper detection
- CPUs without AVX2 now correctly use scalar implementations

**S24 Detection Fix (ARM64 distortion):**
- Fixed audio distortion on 24-bit playback on ARM64 platforms (RPi4, RPi5, etc.)
- Root cause: FFmpeg on ARM64 outputs S24 samples in MSB-aligned format (byte 0 = padding)
- x86 FFmpeg outputs LSB-aligned format (byte 3 = padding)
- Solution: Force MSB-aligned extraction on ARM64 platforms
- Diagnostic: `[00 XX XX XX]` pattern = MSB (ARM), `[XX XX XX 00]` = LSB (x86)

**SDK 148 Track Change Fix:**
- Application-managed memory pattern for `getNewStream(diretta_stream&)`
- Persistent buffer with direct C structure field assignment
- Fixes segmentation faults during track changes

**DSD→PCM Transition Noise:**
- Full `close()` + 800ms delay + fresh `open()` for clean I2S target transitions
- Pre-transition silence buffers (rate-scaled) flush Diretta pipeline

**DSD Rate Change Noise:**
- All DSD rate changes now use full close/reopen (not just downgrades)
- Includes clock domain changes (44.1kHz ↔ 48kHz families)

**PCM Rate Change Noise:**
- PCM rate changes now use full close/reopen approach (200ms delay)
- Previously tried to send silence but playback was already stopped

**PCM 8fs Runtime Format Fix:**
- Runtime verification of frame format in bypass path
- Auto-fallback to resampler if format mismatch detected mid-stream

**FLAC Bypass Bug:**
- Compressed formats correctly excluded from bypass mode
- FLAC always decodes to planar format requiring SwrContext

**44.1kHz Family Drift Fix:**
- Bresenham-style accumulator for fractional frame tracking
- Eliminates gradual underruns from rounding errors

**DSD512 Zen3 Warmup:**
- MTU-aware stabilization buffer scaling
- Consistent warmup TIME regardless of MTU (400ms for DSD512)

**Playlist End Target Release:**
- `release()` function properly disconnects target when playlist ends
- Target can accept connections from other sources

**UPnP Stop Handling:**
- Diretta connection properly closed on UPnP Stop action

### 🔧 Tools & Scripts

**CPU Tuner Auto-Detection:**
- Tuner scripts now auto-detect CPU topology (AMD and Intel)
- Support for any number of cores with/without SMT
- New `detect` command to preview configuration before applying
- Dynamic allocation of housekeeping and renderer CPUs
- Tested with Ryzen 5/7/9 and Intel Core processors
- Clean handoff when switching renderers

### 📦 Installation

**New unified `install.sh` script:**
```bash
chmod +x install.sh
./install.sh
```

**Interactive menu options:**
1. Full installation (dependencies, FFmpeg, build, systemd)
2. Install dependencies only
3. Build only
4. Install systemd service only
5. Configure network only
6. Aggressive Fedora optimization (dedicated servers only)

**Command-line options:**
- `--full` - Full installation
- `--deps` - Dependencies only
- `--build` - Build only
- `--service, -s` - Install systemd service
- `--network, -n` - Configure network

### 🔧 Build System

**FFmpeg Version Detection:**
- Automatic header/library version mismatch detection
- Clear error if compile-time vs runtime versions differ
- Options: `FFMPEG_PATH`, `FFMPEG_LIB_PATH`, `FFMPEG_IGNORE_MISMATCH`

**Architecture Auto-Detection:**
- Automatically selects optimal SDK library variant
- x64: v2 (baseline), v3 (AVX2), v4 (AVX-512), zen4
- ARM64: Standard (4KB pages), k16 (16KB pages for Pi 5)

### 📚 Documentation

- Comprehensive `README.md` for v2.0
- `CLAUDE.md` project brief for contributors
- Technical documentation in `docs/`:
  - `PCM_FIFO_BYPASS_OPTIMIZATION.md`
  - `DSD_CONVERSION_OPTIMIZATION.md`
  - `DSD_BUFFER_OPTIMIZATION.md`
  - `SIMD_OPTIMIZATION_CHANGES.md`
  - `Timing_Variance_Optimization_Report.md`

### 🙏 Credits

- **Yu Harada** - Diretta SDK guidance and `DIRETTA::Sync` API recommendations

#### Key Contributors

- **SwissMountainsBear** - Ported and adapted the core Diretta integration code from his [MPD Diretta Output Plugin](https://github.com/swissmountainsbear/mpd-diretta-output-plugin). The `DIRETTA::Sync` architecture, `getNewStream()` callback implementation, same-format fast path, and buffer management patterns were directly contributed from his plugin. This project would not exist in its current form without his code contribution.

- **leeeanh** - Brilliant optimization strategies that made v2.0 a true low-latency solution:
  - Lock-free SPSC ring buffer design with atomic operations
  - Power-of-2 buffer sizing with bitmask modulo (10-20× faster than division)
  - Cache-line separation (`alignas(64)`) eliminating false sharing
  - Consumer hot path analysis leading to zero heap allocations
  - AVX2 SIMD batch conversion strategy (8-32× throughput improvement)
  - Condition variable flow control replacing blocking sleeps

---

## [1.3.3]

### 🐛 Bug Fixes

**Fixed:** Random playback failure when skipping tracks ("zapping")

Some users experienced an issue where skipping from one track to another would result in no audio playback, even though the progress bar in the UPnP control app continued to advance. Stopping and restarting playback would fix the issue.

**Root causes identified and fixed:**

1. **Play state notification without verification**
   - The UPnP controller was notified "PLAYING" even when the decoder failed to open
   - Now properly checks `AudioEngine::play()` return value before notifying
   - If playback fails, controller is notified "STOPPED" instead

2. **DAC stabilization delay skipped after Auto-STOP**
   - When changing tracks during playback, an "Auto-STOP" is triggered for JPlay iOS compatibility
   - The DAC stabilization delay timer (`lastStopTime`) was not updated during Auto-STOP
   - This could cause the next playback to start before the DAC was ready
   - Now properly records stop time in both manual Stop and Auto-STOP scenarios

**Impact:** More reliable track skipping, especially with rapid navigation through playlists.

---

## [1.3.2]

### 🐛 Bug Fixes

**Fixed:** DSD gapless playback on standard networks (MTU 1500)

If you experienced glitches between DSD tracks, this fixes it!
Works on any network equipment, no configuration needed.

---

## [1.3.1]

### 🐛 Bug Fixes

**Critical:** Fixed freeze after pause >10-20 seconds
- Root cause: Drainage state machine not reset on resume
- Solution: Reset m_isDraining and m_silenceCount flags
- Affects: GentooPlayer and other distributions

### ✨ New Features

**Timestamps:** Automatic [HH:MM:SS.mmm] on all log output
- Enables precise timing analysis
- Helps identify timeouts and race conditions
- Useful for debugging network issues

---

## [1.3.0] - 2026-01-11

### 🚀 NEW FEATURES

**Same-Format Fast Path (Thanks to SwissMountainsBear)**

Track transitions within the same audio format are now dramatically faster.

| Before | After | Improvement |
|--------|-------|-------------|
| 600-1200ms | <50ms | **24× faster** |

How it works:
- Connection kept alive between same-format tracks
- Smart buffer management (DSD: silence clearing, PCM: seek_front)
- Format changes still trigger full reconnection (safe behavior)

**Dynamic Cycle Time Calculation**

Network timing now adapts automatically to audio format characteristics:
- DSD64: ~23ms optimal cycle time (was 10ms fixed)
- PCM 44.1k: ~50ms optimal cycle time (was 10ms fixed)
- DSD512: ~5ms optimal cycle time (high throughput)

**Transfer Mode Option**

Added `--transfer-mode` option:
- **VarMax (default)**: Adaptive cycle timing
- **Fix**: Fixed cycle timing for precise control

```bash
# Fixed timing at 528 Hz
sudo ./DirettaRendererUPnP --target 1 --transfer-mode fix --cycle-time 1893
```

---

## [1.2.1] and earlier

See git history for previous versions.
