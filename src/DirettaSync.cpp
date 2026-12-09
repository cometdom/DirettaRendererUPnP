// SPDX-License-Identifier: MIT
// This file is part of DirettaRendererUPnP.
// See LICENSE for copyright holders and terms.

/**
 * @file DirettaSync.cpp
 * @brief Unified Diretta sync implementation
 *
 * Based on MPD Diretta Output Plugin v0.4.0
 * Preserves DSD planar handling from original UPnP renderer
 */

#include "DirettaSync.h"
#include "PcmFade.h"
#include <Release.hpp>
#include <stdexcept>
#include <iomanip>
#include <type_traits>
#include <utility>
#include <pthread.h>
#include <sched.h>
#include <vector>
#include <sstream>

namespace {

// Parse comma-separated core list (e.g. "6,7,8") into a vector of ints.
// Returns empty vector on parse error or empty input.
std::vector<int> parseCoreListStr(const std::string& spec) {
    std::vector<int> cores;
    if (spec.empty()) return cores;
    std::stringstream ss(spec);
    std::string token;
    while (std::getline(ss, token, ',')) {
        auto start = token.find_first_not_of(" \t");
        auto end = token.find_last_not_of(" \t");
        if (start == std::string::npos) continue;
        token = token.substr(start, end - start + 1);
        try {
            int core = std::stoi(token);
            if (core >= 0) cores.push_back(core);
        } catch (...) {}
    }
    return cores;
}

// G1: Interruptible wait helper for format transitions
// Uses condition variable instead of sleep_for to allow shutdown interruption
// Returns true if wait completed, false if interrupted by wakeup signal
bool interruptibleWait(std::mutex& mutex, std::condition_variable& cv,
                       std::atomic<bool>& wakeupFlag, int timeoutMs) {
    std::unique_lock<std::mutex> lock(mutex);
    bool interrupted = cv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                                   [&wakeupFlag]() { return wakeupFlag.load(std::memory_order_acquire); });
    if (interrupted) {
        wakeupFlag.store(false, std::memory_order_release);  // Reset for next use
    }
    return !interrupted;  // Return true if timeout (normal), false if interrupted
}

// F1: Worker thread priority elevation for reduced jitter
// Sets SCHED_FIFO real-time priority (requires root on Linux)
// Returns true on success, false on failure (logs warning but continues)
bool setRealtimePriority(int priority = 50) {
    struct sched_param param;
    param.sched_priority = priority;

    int ret = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
    if (ret != 0) {
        // Not fatal - may not have CAP_SYS_NICE or running as non-root
        if (g_verbose) {
            std::cerr << "[DirettaSync] Warning: Could not set SCHED_FIFO priority "
                      << priority << " (error " << ret << ")" << std::endl;
        }
        return false;
    }

    if (g_verbose) {
        std::cout << "[DirettaSync] Worker thread set to SCHED_FIFO priority " << priority << std::endl;
    }
    return true;
}

// SDK 150 added a second parameter to Sync::connect(int cpu, bool rapidStart);
// SDK 149 has connect(int) only and still builds and runs this renderer.
// Resolve the overload at compile time instead of pinning the SDK version.
template <typename S, typename = void>
struct SdkHasRapidStart : std::false_type {};
template <typename S>
struct SdkHasRapidStart<S, std::void_t<decltype(std::declval<S&>().connect(int{}, bool{}))>>
    : std::true_type {};

template <typename S>
static bool sdkConnect(S& sync, int cpu, bool rapidStart) {
    if constexpr (SdkHasRapidStart<S>::value) {
        return sync.connect(cpu, rapidStart);
    } else {
        (void)rapidStart;
        return sync.connect(cpu);
    }
}

// Some SDK 149 sub-revisions (the exact download setup.sh fetches varies
// over time, not one fixed snapshot) predate Sync::is_MSmode() — reported by
// ds21 building v2.5.17 on Fedora: "use of undeclared identifier 'is_MSmode'"
// against an SDK 149 that otherwise builds and runs fine. Same compile-time
// resolution as sdkConnect() above, so logNegotiatedProfile() degrades to an
// "n/a" marker instead of failing the whole build on an SDK that simply
// doesn't expose this one diagnostic getter yet.
template <typename S, typename = void>
struct SdkHasMSmode : std::false_type {};
template <typename S>
struct SdkHasMSmode<S, std::void_t<decltype(std::declval<S&>().is_MSmode())>>
    : std::true_type {};

template <typename S>
static std::string sdkMsMode(S& sync) {
    if constexpr (SdkHasMSmode<S>::value) {
        return std::to_string(static_cast<int>(sync.is_MSmode()));
    } else {
        return "n/a";  // this SDK doesn't expose is_MSmode()
    }
}

// SDK 155 removed the public Info::supportMSmode bitmask field in favor of
// three boolean methods (checkSinkSupportMSmode1()/2()/3(), bit0/1/2 of the
// old bitmask respectively); SDK <=150 only has the field. Reconstruct the
// bitmask either way so the three logging call sites below don't need to
// change (same compile-time resolution as sdkConnect()/sdkMsMode() above).
template <typename I, typename = void>
struct SdkHasMSmodeField : std::false_type {};
template <typename I>
struct SdkHasMSmodeField<I, std::void_t<decltype(std::declval<const I&>().supportMSmode)>>
    : std::true_type {};

template <typename I>
static uint16_t sdkMSmodeBitmask(const I& info) {
    if constexpr (SdkHasMSmodeField<I>::value) {
        return info.supportMSmode;
    } else {
        return (info.checkSinkSupportMSmode1() ? 0x01 : 0) |
               (info.checkSinkSupportMSmode2() ? 0x02 : 0) |
               (info.checkSinkSupportMSmode3() ? 0x04 : 0);
    }
}

// SDK 155 added a 10th parameter to Sync::open(): bool diswork ("Enforce a
// workaround during disconnection"), no further documentation beyond that
// one-line doc comment. SDK <=150 only has the 9-arg overload. Resolved at
// compile time like sdkConnect()/sdkMsMode() above. `false` stays closest to
// pre-155 behavior; worth trying `true` if a disconnect-related bug is ever
// chased here — the name is suggestive.
template <typename S, typename = void>
struct SdkHasDiswork : std::false_type {};
template <typename S>
struct SdkHasDiswork<S, std::void_t<decltype(std::declval<S&>().open(
    std::declval<typename S::THRED_MODE>(), std::declval<ACQUA::Clock>(),
    std::declval<uint16_t>(), std::declval<const std::string&>(),
    std::declval<std::uint64_t>(), std::declval<int>(), std::declval<int>(),
    std::declval<int>(), std::declval<typename S::MSMODE>(), std::declval<bool>()))>>
    : std::true_type {};

// SDK 157 dropped the ifno parameter (we always passed 0) and appended two
// optional custom-socket pointers, left at their nullptr defaults.
template <typename S, typename = void>
struct SdkOpenWithoutIfno : std::false_type {};
template <typename S>
struct SdkOpenWithoutIfno<S, std::void_t<decltype(std::declval<S&>().open(
    std::declval<typename S::THRED_MODE>(), std::declval<ACQUA::Clock>(),
    std::declval<const std::string&>(), std::declval<std::uint64_t>(),
    std::declval<int>(), std::declval<int>(), std::declval<int>(),
    std::declval<typename S::MSMODE>(), std::declval<bool>()))>>
    : std::true_type {};

template <typename S>
static bool sdkOpen(S& sync, typename S::THRED_MODE mode, ACQUA::Clock info, uint16_t ifno,
                     const std::string& name, std::uint64_t id, int cpuMain, int cpuOther,
                     int rngOther, typename S::MSMODE msMode) {
    if constexpr (SdkOpenWithoutIfno<S>::value) {
        (void)ifno;
        return sync.open(mode, info, name, id, cpuMain, cpuOther, rngOther, msMode, false);
    } else if constexpr (SdkHasDiswork<S>::value) {
        return sync.open(mode, info, ifno, name, id, cpuMain, cpuOther, rngOther, msMode, false);
    } else {
        return sync.open(mode, info, ifno, name, id, cpuMain, cpuOther, rngOther, msMode);
    }
}

// SDK 155 also removed Find::Setting::Name outright (no replacement) —
// found by build failure against 155, not mentioned in the SDK's own
// changelog/docs we'd seen. Purely cosmetic (self-identification string for
// the discovery request): 3 of this file's 4 Find::Setting sites never set
// it anyway and work fine, so just skip it where the field doesn't exist.
template <typename T, typename = void>
struct SdkHasFindSettingName : std::false_type {};
template <typename T>
struct SdkHasFindSettingName<T, std::void_t<decltype(std::declval<T&>().Name)>>
    : std::true_type {};

template <typename T>
static void setFindSettingNameIfPresent(T& settings, const char* name) {
    if constexpr (SdkHasFindSettingName<T>::value) {
        settings.Name = name;
    } else {
        (void)settings;
        (void)name;
    }
}

class RingAccessGuard {
public:
    RingAccessGuard(std::atomic<int>& users, const std::atomic<bool>& reconfiguring)
        : users_(users), active_(false) {
        if (reconfiguring.load(std::memory_order_acquire)) {
            return;
        }
        // C2: acq_rel ensures increment is visible to beginReconfigure() (release)
        // and that we see m_reconfiguring changes (acquire)
        users_.fetch_add(1, std::memory_order_acq_rel);
        if (reconfiguring.load(std::memory_order_acquire)) {
            // C2: bail-out - never entered guarded section, relaxed is safe
            users_.fetch_sub(1, std::memory_order_relaxed);
            return;
        }
        active_ = true;
    }

    ~RingAccessGuard() {
        if (active_) {
            // C2: release ensures all ring ops complete before decrement
            users_.fetch_sub(1, std::memory_order_release);
        }
    }

    bool active() const { return active_; }

private:
    std::atomic<int>& users_;
    bool active_;
};
} // namespace

//=============================================================================
// Constructor / Destructor
//=============================================================================

DirettaSync::DirettaSync() {
    m_ringBuffer.resize(44100 * 2 * 4, 0x00);
    DIRETTA_LOG("Created");
}

DirettaSync::~DirettaSync() {
    disable();
    DIRETTA_LOG("Destroyed");
}

//=============================================================================
// Initialization (Enable/Disable like MPD)
//=============================================================================

bool DirettaSync::enable(const DirettaConfig& config,
                         std::atomic<bool>* stopSignal) {
    if (m_enabled) {
        DIRETTA_LOG("Already enabled");
        return true;
    }

    m_config = config;
    DIRETTA_LOG("Enabling...");

    if (!discoverTarget(stopSignal)) {
        DIRETTA_LOG("Failed to discover target");
        return false;
    }

    if (!measureMTU()) {
        DIRETTA_LOG("MTU measurement failed, using fallback");
    }

    m_calculator = std::make_unique<DirettaCycleCalculator>(m_effectiveMTU);

    if (!openSyncConnection()) {
        DIRETTA_LOG("Failed to open sync connection");
        return false;
    }

    m_enabled = true;
    std::cout << "[DirettaSync] Enabled, MTU=" << m_effectiveMTU << std::endl;
    return true;
}

void DirettaSync::disable() {
    DIRETTA_LOG("Disabling...");

    // G1: Signal any pending format transition waits to wake up immediately
    {
        std::lock_guard<std::mutex> lock(m_transitionMutex);
        m_transitionWakeup.store(true, std::memory_order_release);
    }
    m_transitionCv.notify_all();

    if (m_open) {
        close();
    }

    if (m_enabled) {
        shutdownWorker();
        DIRETTA::Sync::close();
        m_sdkOpen = false;
        m_calculator.reset();
        m_enabled = false;
    }

    m_hasPreviousFormat = false;
    DIRETTA_LOG("Disabled");
}

bool DirettaSync::openSDK() {
    ACQUA::Clock infoCycle = ACQUA::Clock::MicroSeconds(m_config.infoCycle);

    // SDK accepts only a single core via cpuMain/cpuOther. If the user
    // configured multiple cores, use the first one for the SDK hint —
    // our own worker pinning in startSyncWorker() uses the full set.
    auto audioCores = parseCoreListStr(m_config.cpuAudio);
    auto otherCores = parseCoreListStr(m_config.cpuOther);
    int sdkCpuMain = audioCores.empty() ? -1 : audioCores[0];
    int sdkCpuOther = otherCores.empty() ? -1 : otherCores[0];

    // CPU affinity: when cpuAudio is set, add OCCUPIED flag to enable SDK CPU pinning
    int threadMode = m_config.threadMode;
    if (sdkCpuMain >= 0) {
        threadMode |= 16;  // OCCUPIED = pin thread to CPU
        DIRETTA_LOG("CPU affinity: SDK thread hint core " << sdkCpuMain
                    << " (OCCUPIED mode, threadMode=" << threadMode << ")");
    }

    // Cast to the SDK base type explicitly: DirettaSync declares its own
    // open(const AudioFormat&), which hides DIRETTA::Sync::open() by name
    // from an unqualified/DirettaSync-typed call — sdkOpen()'s SFINAE probe
    // and its sync.open(...) call both need S deduced as DIRETTA::Sync, not
    // DirettaSync, to actually see the SDK's open() overload set.
    return sdkOpen(static_cast<DIRETTA::Sync&>(*this),
        DIRETTA::Sync::THRED_MODE(threadMode),
        infoCycle, 0, "DirettaRenderer", 0x44525400,
        sdkCpuMain, sdkCpuOther, 0, DIRETTA::Sync::MSMODE_AUTO);
}

bool DirettaSync::openSyncConnection() {
    DIRETTA_LOG("Opening DIRETTA::Sync with threadMode=" << m_config.threadMode);

    bool opened = false;
    for (int attempt = 0; attempt < DirettaRetry::OPEN_RETRIES && !opened; attempt++) {
        if (attempt > 0) {
            DIRETTA_LOG("open() retry #" << attempt);
            std::this_thread::sleep_for(std::chrono::milliseconds(DirettaRetry::OPEN_DELAY_MS));
        }
        opened = openSDK();
    }

    if (!opened) {
        DIRETTA_LOG("DIRETTA::Sync::open failed after 3 attempts");
        return false;
    }

    m_sdkOpen = true;
    inquirySupportFormat(m_targetAddress);

    if (g_verbose) {
        logSinkCapabilities();
    }

    return true;
}

//=============================================================================
// Target Discovery
//=============================================================================

bool DirettaSync::discoverTarget(std::atomic<bool>* stopSignal) {
    DIRETTA_LOG("Discovering Diretta target...");

    auto lastLogTime = std::chrono::steady_clock::now();
    bool firstAttempt = true;

    while (true) {
        // Check stop signal (Ctrl+C, etc.)
        if (stopSignal && !stopSignal->load(std::memory_order_acquire)) {
            DIRETTA_LOG("Discovery cancelled");
            return false;
        }

        DIRETTA::Find::Setting findSettings;
        findSettings.Loopback = false;
        findSettings.ProductID = 0;
        setFindSettingNameIfPresent(findSettings, "DirettaRenderer");
        findSettings.MyID = 0x44525400;

        DIRETTA::Find find(findSettings);
        if (!find.open()) {
            DIRETTA_LOG("Failed to open finder");
            if (!stopSignal) return false;  // No retry if no stop signal
            std::this_thread::sleep_for(
                std::chrono::milliseconds(DirettaRetry::DISCOVER_RETRY_MS));
            continue;
        }

        DIRETTA::Find::PortResalts results;
        bool found = find.findOutput(results) && !results.empty();
        find.close();

        if (found) {
            if (!firstAttempt) {
                std::cout << "[DirettaSync] Found target!" << std::endl;
            }
            DIRETTA_LOG("Found " << results.size() << " target(s)");

            if (results.size() == 1 || m_targetIndex == 0) {
                auto it = results.begin();
                m_targetAddress = it->first;
                DIRETTA_LOG("Selected: " << it->second.targetName);
            } else if (m_targetIndex > 0 && m_targetIndex < static_cast<int>(results.size())) {
                auto it = results.begin();
                std::advance(it, m_targetIndex);
                m_targetAddress = it->first;
                DIRETTA_LOG("Selected target #" << (m_targetIndex + 1));
            } else {
                auto it = results.begin();
                m_targetAddress = it->first;
                DIRETTA_LOG("Selected first target: " << it->second.targetName);
            }
            return true;
        }

        // Target not found
        if (!stopSignal) {
            // No stop signal provided — legacy behavior, fail immediately
            DIRETTA_LOG("No Diretta targets found");
            return false;
        }

        // Log periodically (every 5 seconds)
        auto now = std::chrono::steady_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - lastLogTime).count();
        if (firstAttempt || elapsed >= DirettaRetry::DISCOVER_LOG_INTERVAL_MS) {
            std::cout << "[DirettaSync] Target not found, retrying..." << std::endl;
            lastLogTime = now;
        }
        firstAttempt = false;

        // Wait before retry, checking stop signal periodically
        for (int waited = 0; waited < DirettaRetry::DISCOVER_RETRY_MS; waited += 100) {
            if (stopSignal && !stopSignal->load(std::memory_order_acquire)) {
                DIRETTA_LOG("Discovery cancelled");
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}

bool DirettaSync::measureMTU() {
    if (m_mtuOverride > 0) {
        m_effectiveMTU = m_mtuOverride;
        DIRETTA_LOG("Using configured MTU=" << m_effectiveMTU);
        return true;
    }

    if (m_config.mtu > 0) {
        m_effectiveMTU = m_config.mtu;
        DIRETTA_LOG("Using config MTU=" << m_effectiveMTU);
        return true;
    }

    DIRETTA_LOG("Measuring MTU...");

    DIRETTA::Find::Setting findSettings;
    findSettings.Loopback = false;
    findSettings.ProductID = 0;

    DIRETTA::Find find(findSettings);
    if (!find.open()) {
        m_effectiveMTU = m_config.mtuFallback;
        return false;
    }

    uint32_t measuredMTU = 0;
    bool ok = find.measSendMTU(m_targetAddress, measuredMTU);
    find.close();

    if (ok && measuredMTU > 0) {
        m_effectiveMTU = measuredMTU;
        DIRETTA_LOG("Measured MTU=" << m_effectiveMTU);
        return true;
    }

    m_effectiveMTU = m_config.mtuFallback;
    DIRETTA_LOG("MTU measurement failed, using fallback=" << m_effectiveMTU);
    return false;
}

bool DirettaSync::verifyTargetAvailable() {
    DIRETTA::Find::Setting findSettings;
    findSettings.Loopback = false;
    findSettings.ProductID = 0;

    DIRETTA::Find find(findSettings);
    if (!find.open()) return false;

    DIRETTA::Find::PortResalts results;
    bool found = find.findOutput(results) && !results.empty();
    find.close();

    return found;
}

void DirettaSync::listTargets() {
    DIRETTA::Find::Setting findSettings;
    findSettings.Loopback = false;
    findSettings.ProductID = 0;

    DIRETTA::Find find(findSettings);
    if (!find.open()) {
        std::cerr << "Failed to open Diretta finder" << std::endl;
        return;
    }

    DIRETTA::Find::PortResalts results;
    if (!find.findOutput(results) || results.empty()) {
        std::cout << "No Diretta targets found" << std::endl;
        find.close();
        return;
    }

    std::cout << "\nAvailable Diretta Targets (" << results.size() << " found):\n" << std::endl;

    int index = 1;
    for (const auto& target : results) {
        const auto& info = target.second;
        std::cout << "[" << index << "] " << info.targetName << std::endl;

        // Show output/port name if available (differentiates I2S vs USB, etc.)
        if (!info.outputName.empty()) {
            std::cout << "    Output: " << info.outputName << std::endl;
        }

        // Show port numbers
        std::cout << "    Port: IN=" << info.PI << " OUT=" << info.PO;
        if (info.multiport) {
            std::cout << " (multiport)";
        }
        std::cout << std::endl;

        // Show configuration URL if available
        if (!info.config.empty()) {
            std::cout << "    Config: " << info.config << std::endl;
        }

        // Show SDK version
        std::cout << "    Version: " << info.version << std::endl;

        // Show Product ID
        std::cout << "    ProductID: 0x" << std::hex << info.productID << std::dec << std::endl;

        std::cout << std::endl;
        index++;
    }

    find.close();
}

void DirettaSync::logSinkCapabilities() {
    const auto& info = getSinkInfo();
    std::cout << "[DirettaSync] Sink capabilities:" << std::endl;
    std::cout << "[DirettaSync]   PCM: " << (info.checkSinkSupportPCM() ? "YES" : "NO") << std::endl;
    std::cout << "[DirettaSync]   DSD: " << (info.checkSinkSupportDSD() ? "YES" : "NO") << std::endl;
    std::cout << "[DirettaSync]   DSD LSB: " << (info.checkSinkSupportDSDlsb() ? "YES" : "NO") << std::endl;
    std::cout << "[DirettaSync]   DSD MSB: " << (info.checkSinkSupportDSDmsb() ? "YES" : "NO") << std::endl;

    // SDK 148: Log supported multi-stream modes
    // Bitmask: bit0=MS1, bit1=MS2, bit2=MS3 (reconstructed on SDK 155+, see
    // sdkMSmodeBitmask() — the field itself is gone there).
    // Populated by the SDK after the first connection completes, so it reads
    // 0 on the very first track.
    uint16_t msmode = sdkMSmodeBitmask(info);
    if (msmode != 0) {
        std::cout << "[DirettaSync]   MS modes supported: "
                  << ((msmode & 0x01) ? "MS1 " : "")
                  << ((msmode & 0x02) ? "MS2 " : "")
                  << ((msmode & 0x04) ? "MS3 " : "")
                  << std::endl;
        std::cout << "[DirettaSync]   MS mode requested: AUTO (prefers MS3 > MS1 > NONE)" << std::endl;
        // Note: the actual negotiated MS mode (MSmodeSet) is private in the SDK.
        // We infer the active mode from the AUTO algorithm + target capabilities.
        const char* activeMode = "NONE";
        if (msmode & 0x04) activeMode = "MS3";
        else if (msmode & 0x01) activeMode = "MS1";
        std::cout << "[DirettaSync]   MS mode negotiated: " << activeMode
                  << " (AUTO selects highest supported)" << std::endl;
    } else {
        std::cout << "[DirettaSync]   MS modes: (available from next track — target reports capabilities after first connection)"
                  << std::endl;
    }
}

//=============================================================================
// Open/Close (Connection Management)
//=============================================================================

bool DirettaSync::open(const AudioFormat& format) {
    std::lock_guard<std::recursive_mutex> lifecycleLock(m_lifecycleMutex);
    m_openAbortRequested.store(false, std::memory_order_release);
    m_onlineTimeoutOccurred.store(false, std::memory_order_release);
    m_fadeInRequest.store(FADE_CANCEL, std::memory_order_release);  // a track opened here starts bit-exact

    std::cout << "[DirettaSync] ========== OPEN ==========" << std::endl;
    std::cout << "[DirettaSync] Format: " << format.sampleRate << "Hz/"
              << format.bitDepth << "bit/" << format.channels << "ch "
              << (format.isDSD ? "DSD" : "PCM") << std::endl;

    if (!m_enabled) {
        std::cerr << "[DirettaSync] ERROR: Not enabled" << std::endl;
        return false;
    }

    // Reopen SDK if it was released (e.g., after playlist end)
    if (!m_sdkOpen) {
        std::cout << "[DirettaSync] SDK was released, reopening..." << std::endl;
        if (!openSyncConnection()) {
            std::cerr << "[DirettaSync] ERROR: Failed to reopen SDK" << std::endl;
            return false;
        }
        std::cout << "[DirettaSync] SDK reopened successfully" << std::endl;
    }

    bool newIsDsd = format.isDSD;
    bool needFullConnect = true;  // Whether we need connectPrepare/connect/connectWait

    // Fast path: Already open with same format - just reset buffer and resume
    // This avoids the expensive setSink/connect sequence for same-format track transitions
    if (m_open && m_hasPreviousFormat) {
        bool sameFormat = (m_previousFormat.sampleRate == format.sampleRate &&
                          m_previousFormat.bitDepth == format.bitDepth &&
                          m_previousFormat.channels == format.channels &&
                          m_previousFormat.isDSD == format.isDSD);

        std::cout << "[DirettaSync]   Previous: " << m_previousFormat.sampleRate << "Hz/"
                  << m_previousFormat.bitDepth << "bit/" << m_previousFormat.channels << "ch"
                  << (m_previousFormat.isDSD ? " DSD" : " PCM") << std::endl;
        std::cout << "[DirettaSync]   Current:  " << format.sampleRate << "Hz/"
                  << format.bitDepth << "bit/" << format.channels << "ch"
                  << (format.isDSD ? " DSD" : " PCM") << std::endl;

        if (sameFormat) {
            std::cout << "[DirettaSync] Same format - quick resume (no setSink)" << std::endl;

            // Send silence before transition to flush Diretta pipeline
            if (m_isDsdMode.load(std::memory_order_acquire)) {
                playOutShutdownSilence(30, 100);
            }

            // Clear buffer and reset flags
            // NOTE: Do NOT reset m_postOnlineDelayDone for quick resume!
            // The DAC is already stable from the previous track - no need
            // to send additional silence after prefill completes.
            resetRingForRestart();
            m_rebuffering.store(false, std::memory_order_relaxed);
            m_postReconnectRebuffering.store(false, std::memory_order_relaxed);
            // m_postOnlineDelayDone stays true - DAC already stable
            m_stabilizationCount = 0;
            m_stopRequested = false;
            m_draining = false;
            m_silenceBuffersRemaining = 0;
            play();
            m_playing = true;
            m_paused = false;

            // Log MS mode on quick resume — populated after first session
            if (g_logLevel >= LogLevel::DEBUG) {
                const auto& info = getSinkInfo();
                uint16_t msmode = sdkMSmodeBitmask(info);
                if (msmode != 0) {
                    const char* activeMode = "NONE";
                    if (msmode & 0x04) activeMode = "MS3";
                    else if (msmode & 0x01) activeMode = "MS1";
                    DIRETTA_LOG("MS mode negotiated: " << activeMode);
                }
            }

            std::cout << "[DirettaSync] ========== OPEN COMPLETE (quick) ==========" << std::endl;
            return true;
        } else {
            // Format change detected
            bool wasDSD = m_previousFormat.isDSD;
            bool nowDSD = format.isDSD;
            bool nowPCM = !format.isDSD;

            // Detect rate changes (DSD or PCM)
            // DSD512×44.1 (22,579,200 Hz) ↔ DSD512×48 (24,576,000 Hz) requires clock domain change
            bool isDsdRateChange = wasDSD && nowDSD &&
                                   (m_previousFormat.sampleRate != format.sampleRate);
            bool isPcmRateChange = !wasDSD && nowPCM &&
                                   (m_previousFormat.sampleRate != format.sampleRate);

            if (wasDSD && (nowPCM || isDsdRateChange)) {
                // DSD→PCM or any DSD rate change: Full close/reopen for clean transition
                // I2S targets are timing-sensitive and need a clean break
                // Rate changes cause noise if target's internal buffers aren't fully flushed
                // Clock domain changes (44.1kHz ↔ 48kHz family) also require full reset
                // Note: We can't send silence here because playback is already stopped
                // (auto-stop happens before URI change), so getNewStream() isn't being called
                if (nowPCM) {
                    std::cout << "[DirettaSync] DSD->PCM transition - full close/reopen" << std::endl;
                } else {
                    int prevMultiplier = m_previousFormat.sampleRate / 2822400;
                    int newMultiplier = format.sampleRate / 2822400;
                    std::cout << "[DirettaSync] DSD" << (prevMultiplier * 64) << "->DSD"
                              << (newMultiplier * 64) << " rate change - full close/reopen" << std::endl;
                }

                int dsdMultiplier = m_previousFormat.sampleRate / 2822400;  // DSD64=1, DSD512=8
                std::cout << "[DirettaSync] Previous format was DSD" << (dsdMultiplier * 64) << std::endl;

                // Clear any pending silence requests (playback is stopped, can't send anyway)
                m_silenceBuffersRemaining = 0;

                // Stop playback and disconnect
                stop();
                disconnect(true);

                // CRITICAL: Stop worker thread BEFORE closing SDK to prevent use-after-free
                joinWorkerWithTimeout(1000);

                // Now safe to close SDK - worker thread is stopped
                DIRETTA::Sync::close();

                m_open = false;
                m_playing = false;
                m_paused = false;

                // Extended delay for target to fully reset
                // DSD→PCM needs delay for clock domain switch
                // DSD rate downgrade needs time to flush internal buffers
                // G4: Scale delay with DSD rate - higher rates have deeper pipelines
                // G1: Use interruptible wait for responsive shutdown
                int resetDelayMs = 200 * std::max(1, dsdMultiplier);  // 200ms (DSD64) to 1600ms (DSD512)
                std::cout << "[DirettaSync] Waiting " << resetDelayMs
                          << "ms for target to reset..." << std::endl;
                interruptibleWait(m_transitionMutex, m_transitionCv, m_transitionWakeup, resetDelayMs);

                // Check if abort was requested during wait
                if (m_openAbortRequested.load(std::memory_order_acquire)) {
                    std::cout << "[DirettaSync] open() aborted during DSD format transition" << std::endl;
                    m_openAbortRequested.store(false, std::memory_order_release);
                    return false;
                }

                // Reopen DIRETTA::Sync fresh
                if (!openSDK()) {
                    std::cerr << "[DirettaSync] Failed to re-open DIRETTA::Sync" << std::endl;
                    return false;
                }
                std::cout << "[DirettaSync] DIRETTA::Sync reopened" << std::endl;

                // Fall through to full open path (needFullConnect is already true)
            } else if (isPcmRateChange) {
                // PCM rate change: Full close/reopen for clean transition
                // Same issue as DSD - stale samples at old rate cause transition noise
                std::cout << "[DirettaSync] PCM " << m_previousFormat.sampleRate << "Hz->"
                          << format.sampleRate << "Hz rate change - full close/reopen" << std::endl;

                // Clear any pending silence requests
                m_silenceBuffersRemaining = 0;

                // Stop playback and disconnect
                stop();
                disconnect(true);

                // CRITICAL: Stop worker thread BEFORE closing SDK to prevent use-after-free
                joinWorkerWithTimeout(1000);

                // Now safe to close SDK - worker thread is stopped
                DIRETTA::Sync::close();

                m_open = false;
                m_playing = false;
                m_paused = false;

                // Shorter delay for PCM rate change (TEST: reduced from 200 to 100)
                // G1: Use interruptible wait for responsive shutdown
                int resetDelayMs = 100;
                std::cout << "[DirettaSync] Waiting " << resetDelayMs
                          << "ms for target to reset..." << std::endl;
                interruptibleWait(m_transitionMutex, m_transitionCv, m_transitionWakeup, resetDelayMs);

                // Check if abort was requested during wait
                if (m_openAbortRequested.load(std::memory_order_acquire)) {
                    std::cout << "[DirettaSync] open() aborted during PCM rate change" << std::endl;
                    m_openAbortRequested.store(false, std::memory_order_release);
                    return false;
                }

                // Reopen DIRETTA::Sync fresh
                if (!openSDK()) {
                    std::cerr << "[DirettaSync] Failed to re-open DIRETTA::Sync" << std::endl;
                    return false;
                }
                std::cout << "[DirettaSync] DIRETTA::Sync reopened" << std::endl;

                // Fall through to full open path
            } else {
                // Other format changes (PCM→DSD, bit depth change):
                // use existing reopenForFormatChange()
                std::cout << "[DirettaSync] Format change - reopen" << std::endl;
                if (!reopenForFormatChange()) {
                    std::cerr << "[DirettaSync] Failed to reopen for format change" << std::endl;
                    return false;
                }
            }
            needFullConnect = true;
        }
    }

    // Full reset for first open or after format change reopen
    if (needFullConnect) {
        fullReset();

        // Check if abort was requested while we were doing format transition
        if (m_openAbortRequested.load(std::memory_order_acquire)) {
            std::cout << "[DirettaSync] open() aborted before sink configuration" << std::endl;
            m_openAbortRequested.store(false, std::memory_order_release);
            return false;
        }

        // Log MS mode after reopen — may now be populated (not available at
        // first open, becomes available after first connection)
        if (g_logLevel >= LogLevel::DEBUG && m_hasPreviousFormat) {
            const auto& info = getSinkInfo();
            uint16_t msmode = sdkMSmodeBitmask(info);
            if (msmode != 0) {
                const char* activeMode = "NONE";
                if (msmode & 0x04) activeMode = "MS3";
                else if (msmode & 0x01) activeMode = "MS1";
                DIRETTA_LOG("MS mode negotiated: " << activeMode);
            }
        }
    }
    bool newIsDoP = format.isDSD && g_dopEnabled;
    m_isDsdMode.store(newIsDsd && !newIsDoP, std::memory_order_release);
    m_isRemoteStream.store(format.isRemoteStream, std::memory_order_release);

    if (format.isRemoteStream) {
        std::cout << "[DirettaSync] Remote stream detected - using larger buffer" << std::endl;
    }

    uint32_t effectiveSampleRate;
    int effectiveChannels = format.channels;
    int bitsPerSample;

    if (newIsDoP) {
        // DoP: DSD encoded as 24-bit PCM for the Diretta target — or, on a
        // sink that refuses plain 24-bit, 32-bit (hoorna/Alfred, 2026-10):
        // measured on a Target with PCM24bit disabled, behind a DAC whose
        // own ALSA info reports S32_LE only — the Target was already
        // container-converting DoP to 32-bit one layer further down in that
        // setup regardless; this just lets open() accept that container
        // instead of refusing DoP outright. See pushDSDToDoP()'s comment
        // for the byte layout (same marker-on-top convention either way).
        // PCM rate = DSD bit rate / 16 (2 DSD bytes per PCM frame × 8 bits)
        uint32_t dsdBitRate = format.sampleRate;
        uint32_t pcmRate = dsdBitRate / 16;
        effectiveSampleRate = pcmRate;

        std::cout << "[DirettaSync] DoP mode: DSD" << (dsdBitRate / 2822400 * 64)
                  << " -> " << pcmRate << "Hz PCM" << std::endl;
        DIRETTA_LOG("DoP: dsdBitRate=" << dsdBitRate << " pcmRate=" << pcmRate);

        int acceptedBits = 0;
        if (!configureSinkPCM(static_cast<int>(pcmRate), format.channels, 24, acceptedBits)
            || (acceptedBits != 24 && acceptedBits != 32)) {
            // DoP needs the marker byte at the exact top of a 24- or 32-bit
            // word; a 16-bit sink can't carry it either way.
            std::cerr << "[DirettaSync] DoP needs a 24-bit or 32-bit PCM sink at " << pcmRate << "Hz" << std::endl;
            return false;
        }
        bitsPerSample = acceptedBits;
        int direttaBps = (acceptedBits == 32) ? 4 : 3;
        // isDoPMode=true: sets m_isDoPMode atomic before the gen bump.
        // inputBps matches direttaBps (not the DSD source's own width)
        // because pushDSDToDoP() builds the exact on-wire word itself; the
        // ring's generic pack/upsample/truncate flags must all stay off.
        configureRingPCM(static_cast<int>(pcmRate), format.channels, direttaBps, direttaBps, true);
    } else if (m_isDsdMode.load(std::memory_order_acquire)) {
        uint32_t dsdBitRate = format.sampleRate;
        uint32_t byteRate = dsdBitRate / 8;
        effectiveSampleRate = dsdBitRate;
        bitsPerSample = 1;

        DIRETTA_LOG("DSD: bitRate=" << dsdBitRate << " byteRate=" << byteRate);

        configureSinkDSD(dsdBitRate, format.channels, format);
        configureRingDSD(byteRate, format.channels);
    } else {
        effectiveSampleRate = format.sampleRate;

        int acceptedBits = 0;
        if (!configureSinkPCM(format.sampleRate, format.channels, format.bitDepth, acceptedBits)) {
            // Unsupported format is a per-track condition, not a crash: the
            // renderer reports the failure and moves on to the next track.
            return false;
        }
        bitsPerSample = acceptedBits;

        int direttaBps = (acceptedBits == 32) ? 4 : (acceptedBits == 24) ? 3 : 2;
        int inputBps = (format.bitDepth == 32 || format.bitDepth == 24) ? 4 : 2;

        configureRingPCM(format.sampleRate, format.channels, direttaBps, inputBps);
    }

    unsigned int cycleTimeUs = calculateCycleTime(effectiveSampleRate, effectiveChannels, bitsPerSample);
    ACQUA::Clock cycleTime = ACQUA::Clock::MicroSeconds(cycleTimeUs);

    // Initial delay - Target needs time to prepare for new format
    // Longer delay for first open/reconnect, shorter for reconfigure
    int initialDelayMs = needFullConnect ? 500 : 200;
    std::this_thread::sleep_for(std::chrono::milliseconds(initialDelayMs));

    // setSink reconfiguration
    bool sinkSet = false;
    int maxAttempts = needFullConnect ? DirettaRetry::SETSINK_RETRIES_FULL : DirettaRetry::SETSINK_RETRIES_QUICK;
    int retryDelayMs = needFullConnect ? DirettaRetry::SETSINK_DELAY_FULL_MS : DirettaRetry::SETSINK_DELAY_QUICK_MS;
    // setSink()'s 2nd argument is the SINK BUFFER TIME ("if zero use default
    // sink buffer time" — Sync.hpp), not the host cycle time. v2.5.15 passed
    // the cycle time here (one MTU of audio: ~14 ms at 44.1 kHz/24-bit and
    // ~1.35 ms at DSD256 with MTU 3824). That is kept
    // as the default so nothing changes silently; --sink-buffer-ms 0 asks for
    // the sink's own default, >0 a value in ms.
    ACQUA::Clock sinkBuffer = (m_config.sinkBufferMs < 0) ? cycleTime
        : (m_config.sinkBufferMs == 0) ? ACQUA::Clock::MicroSeconds(0)
        : ACQUA::Clock::MilliSeconds(m_config.sinkBufferMs);
    for (int attempt = 0; attempt < maxAttempts && !sinkSet; attempt++) {
        if (attempt > 0) {
            DIRETTA_LOG("setSink retry #" << attempt);
            std::this_thread::sleep_for(std::chrono::milliseconds(retryDelayMs));
        }
        sinkSet = setSink(m_targetAddress, sinkBuffer, false, m_effectiveMTU);
    }

    if (!sinkSet) {
        std::cerr << "[DirettaSync] Failed to set sink after " << maxAttempts << " attempts" << std::endl;
        return false;
    }

    // Apply the sink format determined earlier by configureSinkPCM()/
    // configureSinkDSD() — deferred until now because setSinkConfigure()
    // must be called AFTER setSink(), not before (see m_pendingSinkFormat's
    // doc comment; Yu Harada, 2026-09-06).
    setSinkConfigure(m_pendingSinkFormat);

    // SDK 148: Query format support after setSink to initialize internal structures
    // This may be required for stream objects to be properly allocated
    if (needFullConnect) {
        inquirySupportFormat(m_targetAddress);
    }

    applyTransferMode(m_config.transferMode, cycleTime);
    logNegotiatedProfile("after applyTransferMode");
    alignBufferToNegotiatedCycle();

    // Connect sequence - only needed after disconnect
    if (needFullConnect) {
        if (!connectPrepare()) {
            std::cerr << "[DirettaSync] connectPrepare failed" << std::endl;
            return false;
        }

        // connect()'s 1st argument is the "CPU number occupied by the send
        // thread (default -1 not set CPU occupied)" — Sync.hpp (SDK 150 wording).
        // Earlier versions passed 0, i.e. asked the SDK to occupy CPU 0 — the
        // housekeeping core carrying every IRQ — while the worker was pinned to
        // --cpu-audio. Use the same core as the worker; unpinned, 0 as before
        // (the SDK's own sample host passes 0 too).
        auto audioCores = parseCoreListStr(m_config.cpuAudio);
        int sdkConnectCpu = audioCores.empty() ? 0 : audioCores[0];

        if (m_config.rapidStart && !SdkHasRapidStart<DIRETTA::Sync>::value) {
            LOG_WARN("[DirettaSync] --rapid-start needs SDK 150+ (built against "
                     << DIRETTA::ReleaseNo << "), ignored");
        }

        bool connected = false;
        for (int attempt = 0; attempt < DirettaRetry::CONNECT_RETRIES && !connected; attempt++) {
            if (attempt > 0) {
                DIRETTA_LOG("connect retry #" << attempt);
                std::this_thread::sleep_for(std::chrono::milliseconds(DirettaRetry::CONNECT_DELAY_MS));
            }
            connected = sdkConnect(*this, sdkConnectCpu, m_config.rapidStart);
        }

        if (!connected) {
            std::cerr << "[DirettaSync] connect failed" << std::endl;
            return false;
        }

        if (!connectWait()) {
            std::cerr << "[DirettaSync] connectWait failed" << std::endl;
            disconnect();
            return false;
        }
        logNegotiatedProfile("after connectWait");
        alignBufferToNegotiatedCycle();
    } else {
        DIRETTA_LOG("Skipping connect sequence (still connected)");
    }

    // Clear buffer and start playback
    m_ringBuffer.clear();
    m_prefillComplete = false;
    m_postOnlineDelayDone = false;

    play();

    if (!waitForOnline(m_config.onlineWaitMs)) {
        DIRETTA_LOG("WARNING: Did not come online within timeout");
        // Allow sendAudio() to fill the ring so the target can transition online.
        // Without this, the deadlock: no audio → ring empty → silence → never online.
        m_onlineTimeoutOccurred.store(true, std::memory_order_release);
    }

    m_postOnlineDelayDone = false;
    m_stabilizationCount = 0;

    // Save format state
    m_previousFormat = format;
    m_hasPreviousFormat = true;
    m_currentFormat = format;

    m_open = true;
    m_playing = true;
    m_paused = false;

    std::cout << "[DirettaSync] ========== OPEN COMPLETE ==========" << std::endl;
    return true;
}

void DirettaSync::close() {
    std::lock_guard<std::recursive_mutex> lifecycleLock(m_lifecycleMutex);

    std::cout << "[DirettaSync] Close()" << std::endl;

    if (!m_open) {
        DIRETTA_LOG("Not open");
        return;
    }

    // Signal any running open() to abort
    m_openAbortRequested.store(true, std::memory_order_release);
    m_transitionWakeup.store(true, std::memory_order_release);
    m_transitionCv.notify_all();

    // Request shutdown silence
    playOutShutdownSilence(m_isDsdMode.load(std::memory_order_acquire) ? 50 : 20, 150);

    m_stopRequested = true;

    stop();
    disconnect(true);  // Wait for proper disconnection before returning

    // CRITICAL: Stop worker thread BEFORE closing SDK to prevent use-after-free
    // (same hazard reopenForFormatChange() already guards against below - this
    // call used to run after DIRETTA::Sync::close(), leaving the worker thread
    // free to still be inside DIRETTA::Sync::syncWorker() while the SDK object
    // tore itself down on the calling thread. SDK <=158 apparently tolerated
    // the race; SDK 160 crashed inside syncWorker() - reported by
    // SwissMountainsBear/Pierre, 2026-11-21)
    joinWorkerWithTimeout(1000);

    // SDK 148: Close SDK completely to allow clean reopen on next track
    DIRETTA::Sync::close();
    m_sdkOpen = false;

    // Brief delay for target to process disconnect (like reopenForFormatChange)
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    m_open = false;
    m_playing = false;
    m_paused = false;
    m_rebuffering.store(false, std::memory_order_relaxed);
    m_postReconnectRebuffering.store(false, std::memory_order_relaxed);

    // Reset cached consumer generation to force reload on next getNewStream()
    m_cachedConsumerGen = UINT32_MAX;

    m_openAbortRequested.store(false, std::memory_order_release);
    DIRETTA_LOG("Close() done (SDK closed)");
}

void DirettaSync::release() {
    std::lock_guard<std::recursive_mutex> lifecycleLock(m_lifecycleMutex);

    std::cout << "[DirettaSync] Release() - fully releasing target" << std::endl;

    // First do a normal close if still open
    if (m_open) {
        close();
    }

    // Now fully close the SDK connection so target is released
    if (m_sdkOpen) {
        DIRETTA_LOG("Closing SDK connection...");

        // Shutdown worker thread
        joinWorkerWithTimeout(1000);

        // Close SDK-level connection
        DIRETTA::Sync::close();
        m_sdkOpen = false;

        // Brief delay to ensure target processes the disconnect
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        std::cout << "[DirettaSync] Target released" << std::endl;
    }

    // Clear format state so next open() starts fresh
    m_hasPreviousFormat = false;

    // v2.0.1 FIX: Reset cached consumer generation to force reload on next getNewStream()
    m_cachedConsumerGen = UINT32_MAX;
}

bool DirettaSync::reopenForFormatChange() {
    DIRETTA_LOG("reopenForFormatChange: stopping...");

    stop();
    disconnect(true);

    // CRITICAL: Stop worker thread BEFORE closing SDK to prevent use-after-free
    joinWorkerWithTimeout(1000);

    // Now safe to close SDK - worker thread is stopped
    DIRETTA::Sync::close();

    // G1: Use interruptible wait for responsive shutdown
    DIRETTA_LOG("Waiting " << m_config.formatSwitchDelayMs << "ms...");
    interruptibleWait(m_transitionMutex, m_transitionCv, m_transitionWakeup,
                      static_cast<int>(m_config.formatSwitchDelayMs));

    // Check if abort was requested during wait
    if (m_openAbortRequested.load(std::memory_order_acquire)) {
        std::cout << "[DirettaSync] reopenForFormatChange() aborted" << std::endl;
        m_openAbortRequested.store(false, std::memory_order_release);
        return false;
    }

    if (!openSDK()) {
        std::cerr << "[DirettaSync] Failed to re-open sync" << std::endl;
        return false;
    }

    // NOTE: Do NOT call setSink() or inquirySupportFormat() here!
    // The caller will handle all configuration with the proper cycleTime
    // calculated from the new format. Calling setSink() twice with different
    // parameters corrupts SDK 148's internal stream state.

    DIRETTA_LOG("reopenForFormatChange complete (SDK reopened, awaiting caller config)");
    return true;
}

void DirettaSync::fullReset() {
    DIRETTA_LOG("fullReset()");

    m_stopRequested = true;
    m_draining = false;

    int waitCount = 0;
    while (m_workerActive.load(std::memory_order_acquire) && waitCount < 50) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        waitCount++;
    }

    {
        std::lock_guard<std::mutex> lock(m_configMutex);
        ReconfigureGuard guard(*this);

        m_prefillComplete = false;
        m_postOnlineDelayDone = false;
        m_silenceBuffersRemaining = 0;
        m_stabilizationCount = 0;
        m_streamCount = 0;
        m_pushCount = 0;
        m_popCount = 0;
        m_rebuffering.store(false, std::memory_order_relaxed);
        m_postReconnectRebuffering.store(false, std::memory_order_relaxed);
        m_isDsdMode.store(false, std::memory_order_release);
        m_isDoPMode.store(false, std::memory_order_release);
        m_needDsdBitReversal.store(false, std::memory_order_release);
        m_needDsdByteSwap.store(false, std::memory_order_release);
        m_isLowBitrate.store(false, std::memory_order_release);
        m_isRemoteStream.store(false, std::memory_order_release);
        m_need24BitPack.store(false, std::memory_order_release);
        m_need16To32Upsample.store(false, std::memory_order_release);
        m_need16To24Upsample.store(false, std::memory_order_release);
        m_need32To16Truncate.store(false, std::memory_order_release);
        m_bytesPerFrame.store(0, std::memory_order_release);
        m_framesPerBufferRemainder.store(0, std::memory_order_release);
        m_framesPerBufferAccumulator.store(0, std::memory_order_release);

        m_ringBuffer.clear();
    }

    // v2.0.1 FIX: Reset cached consumer generation to force reload on next getNewStream()
    m_cachedConsumerGen = UINT32_MAX;

    m_stopRequested = false;
}

//=============================================================================
// Sink Configuration
//=============================================================================

bool DirettaSync::configureSinkPCM(int rate, int channels, int inputBits, int& acceptedBits) {
    std::lock_guard<std::mutex> lock(m_configMutex);

    DIRETTA::FormatConfigure fmt;
    fmt.setSpeed(rate);
    fmt.setChannel(channels);

    // Candidate sink widths, in order of preference for this input. 32-bit
    // is never offered FIRST to a 16/24-bit source (v2.4.4: DACs such as the
    // TEAC UD-701N announce 32-bit at the Diretta level but are physically
    // 24-bit and play silence/noise) — it is only a last resort on a sink
    // that refuses 24-bit, where it is lossless for us (the ring holds S24
    // in an S32 container; the 32-bit sink path is a plain copy) and beats
    // a truncation to 16 or a hard failure.
    //  - 32-bit input: 32 → 24 → 16
    //  - 24-bit input: 24 → 32 → 16
    //  - 16-bit input: 24 → 16 → 32 (the historical 24 → 16, plus 32 as last resort)
    int order[3];
    if (inputBits >= 32)      { order[0] = 32; order[1] = 24; order[2] = 16; }
    else if (inputBits == 24) { order[0] = 24; order[1] = 32; order[2] = 16; }
    else                      { order[0] = 24; order[1] = 16; order[2] = 32; }

    for (int bits : order) {
        fmt.setFormat(bits == 32 ? DIRETTA::FormatID::FMT_PCM_SIGNED_32
                    : bits == 24 ? DIRETTA::FormatID::FMT_PCM_SIGNED_24
                                 : DIRETTA::FormatID::FMT_PCM_SIGNED_16);
        if (!checkSinkSupport(fmt)) continue;
        // Stashed, not applied yet — setSinkConfigure() must be called AFTER
        // setSink(), not before (see m_pendingSinkFormat's doc comment).
        m_pendingSinkFormat = fmt;
        acceptedBits = bits;
        if (bits < inputBits) {
            LOG_WARN("[DirettaSync] Sink accepts " << bits << "-bit only for a "
                     << inputBits << "-bit source at " << rate << "Hz — truncating");
        } else if (bits == 32 && inputBits < 32) {
            LOG_INFO("[DirettaSync] Sink refused " << inputBits << "-bit at " << rate
                     << "Hz — using 32-bit (lossless; v2.4.4: DACs that announce 32-bit but are "
                     << "physically 24-bit may play noise)");
        }
        DIRETTA_LOG("Sink PCM: " << rate << "Hz " << channels << "ch " << bits << "-bit");
        return true;
    }

    LOG_ERROR("[DirettaSync] No supported PCM format for " << rate << "Hz "
              << channels << "ch " << inputBits << "-bit");
    return false;
}

void DirettaSync::configureSinkDSD(uint32_t dsdBitRate, int channels, const AudioFormat& format) {
    std::lock_guard<std::mutex> lock(m_configMutex);

    DIRETTA_LOG("DSD: bitRate=" << dsdBitRate << " ch=" << channels);

    // Source format: DSF=LSB, DFF=MSB
    bool sourceIsLSB = (format.dsdFormat == AudioFormat::DSDFormat::DSF);
    DIRETTA_LOG("Source DSD format: " << (sourceIsLSB ? "LSB (DSF)" : "MSB (DFF)"));

    const auto& info = getSinkInfo();
    DIRETTA_LOG("Sink DSD support: " << (info.checkSinkSupportDSD() ? "YES" : "NO"));
    DIRETTA_LOG("Sink DSD LSB: " << (info.checkSinkSupportDSDlsb() ? "YES" : "NO"));
    DIRETTA_LOG("Sink DSD MSB: " << (info.checkSinkSupportDSDmsb() ? "YES" : "NO"));

    DIRETTA::FormatConfigure fmt;
    fmt.setSpeed(dsdBitRate);
    fmt.setChannel(channels);

    // Try LSB | BIG first (most common for DSF files)
    fmt.setFormat(DIRETTA::FormatID::FMT_DSD1 |
                  DIRETTA::FormatID::FMT_DSD_SIZ_32 |
                  DIRETTA::FormatID::FMT_DSD_LSB |
                  DIRETTA::FormatID::FMT_DSD_BIG);
    if (checkSinkSupport(fmt)) {
        // Stashed, not applied yet — setSinkConfigure() must be called AFTER
        // setSink(), not before (see m_pendingSinkFormat's doc comment).
        m_pendingSinkFormat = fmt;
        m_needDsdBitReversal.store(!sourceIsLSB, std::memory_order_release);  // Reverse if source is MSB (DFF)
        m_needDsdByteSwap.store(false, std::memory_order_release);  // BIG endian = no swap
        // Set cached conversion mode: no swap, maybe bit reverse
        m_dsdConversionMode.store(m_needDsdBitReversal.load(std::memory_order_acquire)
            ? DirettaRingBuffer::DSDConversionMode::BitReverseOnly
            : DirettaRingBuffer::DSDConversionMode::Passthrough, std::memory_order_release);
        DIRETTA_LOG("Sink DSD: LSB | BIG"
                    << (m_needDsdBitReversal.load(std::memory_order_acquire) ? " (bit reversal)" : "")
                    << " mode=" << static_cast<int>(m_dsdConversionMode.load(std::memory_order_relaxed)));
        return;
    }

    // Try MSB | BIG
    fmt.setFormat(DIRETTA::FormatID::FMT_DSD1 |
                  DIRETTA::FormatID::FMT_DSD_SIZ_32 |
                  DIRETTA::FormatID::FMT_DSD_MSB |
                  DIRETTA::FormatID::FMT_DSD_BIG);
    if (checkSinkSupport(fmt)) {
        // Stashed, not applied yet — setSinkConfigure() must be called AFTER
        // setSink(), not before (see m_pendingSinkFormat's doc comment).
        m_pendingSinkFormat = fmt;
        m_needDsdBitReversal.store(sourceIsLSB, std::memory_order_release);  // Reverse if source is LSB (DSF)
        m_needDsdByteSwap.store(false, std::memory_order_release);  // BIG endian = no swap
        // Set cached conversion mode: no swap, maybe bit reverse
        m_dsdConversionMode.store(m_needDsdBitReversal.load(std::memory_order_acquire)
            ? DirettaRingBuffer::DSDConversionMode::BitReverseOnly
            : DirettaRingBuffer::DSDConversionMode::Passthrough, std::memory_order_release);
        DIRETTA_LOG("Sink DSD: MSB | BIG"
                    << (m_needDsdBitReversal.load(std::memory_order_acquire) ? " (bit reversal)" : "")
                    << " mode=" << static_cast<int>(m_dsdConversionMode.load(std::memory_order_relaxed)));
        return;
    }

    // Try LSB | LITTLE
    fmt.setFormat(DIRETTA::FormatID::FMT_DSD1 |
                  DIRETTA::FormatID::FMT_DSD_SIZ_32 |
                  DIRETTA::FormatID::FMT_DSD_LSB |
                  DIRETTA::FormatID::FMT_DSD_LITTLE);
    if (checkSinkSupport(fmt)) {
        // Stashed, not applied yet — setSinkConfigure() must be called AFTER
        // setSink(), not before (see m_pendingSinkFormat's doc comment).
        m_pendingSinkFormat = fmt;
        m_needDsdBitReversal.store(!sourceIsLSB, std::memory_order_release);
        m_needDsdByteSwap.store(true, std::memory_order_release);  // LITTLE endian = swap bytes
        // Set cached conversion mode: always swap, maybe bit reverse
        m_dsdConversionMode.store(m_needDsdBitReversal.load(std::memory_order_acquire)
            ? DirettaRingBuffer::DSDConversionMode::BitReverseAndSwap
            : DirettaRingBuffer::DSDConversionMode::ByteSwapOnly, std::memory_order_release);
        DIRETTA_LOG("Sink DSD: LSB | LITTLE"
                    << (m_needDsdBitReversal.load(std::memory_order_acquire) ? " (bit reversal)" : "")
                    << " (byte swap) mode=" << static_cast<int>(m_dsdConversionMode.load(std::memory_order_relaxed)));
        return;
    }

    // Try MSB | LITTLE
    fmt.setFormat(DIRETTA::FormatID::FMT_DSD1 |
                  DIRETTA::FormatID::FMT_DSD_SIZ_32 |
                  DIRETTA::FormatID::FMT_DSD_MSB |
                  DIRETTA::FormatID::FMT_DSD_LITTLE);
    if (checkSinkSupport(fmt)) {
        // Stashed, not applied yet — setSinkConfigure() must be called AFTER
        // setSink(), not before (see m_pendingSinkFormat's doc comment).
        m_pendingSinkFormat = fmt;
        m_needDsdBitReversal.store(sourceIsLSB, std::memory_order_release);
        m_needDsdByteSwap.store(true, std::memory_order_release);  // LITTLE endian = swap bytes
        // Set cached conversion mode: always swap, maybe bit reverse
        m_dsdConversionMode.store(m_needDsdBitReversal.load(std::memory_order_acquire)
            ? DirettaRingBuffer::DSDConversionMode::BitReverseAndSwap
            : DirettaRingBuffer::DSDConversionMode::ByteSwapOnly, std::memory_order_release);
        DIRETTA_LOG("Sink DSD: MSB | LITTLE"
                    << (m_needDsdBitReversal.load(std::memory_order_acquire) ? " (bit reversal)" : "")
                    << " (byte swap) mode=" << static_cast<int>(m_dsdConversionMode.load(std::memory_order_relaxed)));
        return;
    }

    // Last resort - assume LSB | BIG target
    fmt.setFormat(DIRETTA::FormatID::FMT_DSD1);
    if (checkSinkSupport(fmt)) {
        // Stashed, not applied yet — setSinkConfigure() must be called AFTER
        // setSink(), not before (see m_pendingSinkFormat's doc comment).
        m_pendingSinkFormat = fmt;
        m_needDsdBitReversal.store(!sourceIsLSB, std::memory_order_release);
        m_needDsdByteSwap.store(false, std::memory_order_release);
        DIRETTA_LOG("Sink DSD: FMT_DSD1 only"
                    << (m_needDsdBitReversal.load(std::memory_order_acquire) ? " (bit reversal)" : ""));

        // Set cached conversion mode for optimized DSD path
        bool needReverse = m_needDsdBitReversal.load(std::memory_order_acquire);
        bool needSwap = m_needDsdByteSwap.load(std::memory_order_acquire);
        if (needReverse && needSwap) {
            m_dsdConversionMode.store(DirettaRingBuffer::DSDConversionMode::BitReverseAndSwap, std::memory_order_release);
        } else if (needReverse) {
            m_dsdConversionMode.store(DirettaRingBuffer::DSDConversionMode::BitReverseOnly, std::memory_order_release);
        } else if (needSwap) {
            m_dsdConversionMode.store(DirettaRingBuffer::DSDConversionMode::ByteSwapOnly, std::memory_order_release);
        } else {
            m_dsdConversionMode.store(DirettaRingBuffer::DSDConversionMode::Passthrough, std::memory_order_release);
        }
        DIRETTA_LOG("DSD conversion mode: " << static_cast<int>(m_dsdConversionMode.load(std::memory_order_relaxed)));
        return;
    }

    throw std::runtime_error("No supported DSD format found");
}

//=============================================================================
// Ring Buffer Configuration
//=============================================================================

void DirettaSync::configureRingPCM(int rate, int channels, int direttaBps, int inputBps, bool isDoPMode) {
    std::lock_guard<std::mutex> lock(m_configMutex);
    ReconfigureGuard guard(*this);

    m_sampleRate.store(rate, std::memory_order_release);
    m_channels.store(channels, std::memory_order_release);
    m_bytesPerSample.store(direttaBps, std::memory_order_release);
    m_inputBytesPerSample.store(inputBps, std::memory_order_release);
    m_need24BitPack.store(direttaBps == 3 && inputBps == 4, std::memory_order_release);
    m_need16To32Upsample.store(direttaBps == 4 && inputBps == 2, std::memory_order_release);
    m_need16To24Upsample.store(direttaBps == 3 && inputBps == 2, std::memory_order_release);
    m_need32To16Truncate.store(direttaBps == 2 && inputBps == 4, std::memory_order_release);
    m_isDsdMode.store(false, std::memory_order_release);
    m_isDoPMode.store(isDoPMode, std::memory_order_release);
    m_needDsdBitReversal.store(false, std::memory_order_release);
    m_needDsdByteSwap.store(false, std::memory_order_release);
    m_isLowBitrate.store(direttaBps <= 2 && rate <= 48000, std::memory_order_release);
    m_dsdConversionMode.store(DirettaRingBuffer::DSDConversionMode::Passthrough, std::memory_order_release);

    // Increment format generation to invalidate cached values in sendAudio
    m_formatGeneration.fetch_add(1, std::memory_order_release);
    // C1: Also increment consumer generation for getNewStream
    m_consumerStateGen.fetch_add(1, std::memory_order_release);

    size_t bytesPerSecond = static_cast<size_t>(rate) * channels * direttaBps;
    bool remoteStream = m_isRemoteStream.load(std::memory_order_acquire);
    float bufferSeconds;
    // Use config override if provided, else default
    if (remoteStream && m_config.pcmRemoteBufferSeconds > 0) {
        bufferSeconds = m_config.pcmRemoteBufferSeconds;
    } else if (!remoteStream && m_config.pcmBufferSeconds > 0) {
        bufferSeconds = m_config.pcmBufferSeconds;
    } else {
        bufferSeconds = DirettaBuffer::pcmBufferSeconds(static_cast<uint32_t>(rate), remoteStream);
    }
    size_t ringSize = DirettaBuffer::calculateBufferSize(bytesPerSecond, bufferSeconds);

    m_ringBuffer.resize(ringSize, 0x00);
    // Packing a 32-bit container to 24 bits: FFmpeg only ever left-justifies
    // (S24 in S32 and true 32-bit alike), so the ring must take bytes 1-3.
    // resize() forgot the hint and the renderer only sets it for 24-bit
    // sources; a 32-bit source on a sink that refuses 32-bit therefore fell
    // back to sample sniffing, which picks LSB on real 32-bit data (ARM used
    // to hide that by forcing MSB). Set it here, for every such format.
    if (direttaBps == 3 && inputBps == 4) {
        m_ringBuffer.setS24PackModeHint(DirettaRingBuffer::S24PackMode::MsbAligned);
    }
    ringSize = m_ringBuffer.size();

    int bytesPerFrame = channels * direttaBps;

    // Calculate bytesPerBuffer to match DirettaCycleCalculator
    // The cycle time is calculated as: cycleTimeUs = (efficientMTU / bytesPerSecond) * 1000000
    // SDK's m_effectiveMTU already accounts for IP/UDP headers, only Diretta overhead (~3 bytes)
    // Tested by Hoorna: OVERHEAD=3 works at MTU 1500
    constexpr int OVERHEAD = 3;
    int efficientMTU = static_cast<int>(m_effectiveMTU) - OVERHEAD;
    if (efficientMTU < 64) efficientMTU = 1497;  // Fallback (1500 - 3)

    // Align to frame boundary for clean audio
    int framesPerBuffer = efficientMTU / bytesPerFrame;
    int bytesPerBuffer = framesPerBuffer * bytesPerFrame;

    // For low sample rates (<=96kHz), 1ms worth of data fits in MTU, use that instead
    // This gives better timing resolution and matches original behavior
    int bytesPerMs = (rate / 1000) * bytesPerFrame;
    if (bytesPerMs <= efficientMTU) {
        // Low sample rate: use 1ms buffers with drift correction for 44.1kHz family
        int framesBase = rate / 1000;
        int framesRemainder = rate % 1000;
        bytesPerBuffer = framesBase * bytesPerFrame;

        m_bytesPerFrame.store(bytesPerFrame, std::memory_order_release);
        m_framesPerBufferRemainder.store(static_cast<uint32_t>(framesRemainder), std::memory_order_release);
        m_framesPerBufferAccumulator.store(0, std::memory_order_release);
        m_bytesPerBuffer.store(bytesPerBuffer, std::memory_order_release);

        DIRETTA_LOG("PCM buffer (1ms): " << bytesPerBuffer << " bytes (" << framesBase << " frames)");
    } else {
        // High sample rate: use MTU-sized buffers, no drift correction needed
        // Cycle time and buffer size are matched via DirettaCycleCalculator
        m_bytesPerFrame.store(bytesPerFrame, std::memory_order_release);
        m_framesPerBufferRemainder.store(0, std::memory_order_release);
        m_framesPerBufferAccumulator.store(0, std::memory_order_release);
        m_bytesPerBuffer.store(bytesPerBuffer, std::memory_order_release);

        DIRETTA_LOG("PCM buffer (MTU): " << bytesPerBuffer << " bytes (" << framesPerBuffer << " frames)");
    }

    resetStreamStats();

    bool highRate = static_cast<uint32_t>(rate) > DirettaBuffer::HIGHRATE_THRESHOLD;
    // Use config override if provided, else default
    unsigned int prefillMsOverride = 0;
    if (remoteStream && m_config.pcmRemotePrefillMs > 0) {
        prefillMsOverride = m_config.pcmRemotePrefillMs;
    } else if (!remoteStream && m_config.pcmPrefillMs > 0) {
        prefillMsOverride = m_config.pcmPrefillMs;
    }
    if (prefillMsOverride > 0 && !highRate) {
        m_prefillTarget = (bytesPerSecond * prefillMsOverride) / 1000;
        m_prefillTarget = std::max(m_prefillTarget, DirettaBuffer::MIN_PREFILL_BYTES);
    } else {
        m_prefillTarget = DirettaBuffer::calculatePrefill(bytesPerSecond, false,
            m_isLowBitrate.load(std::memory_order_acquire), remoteStream,
            static_cast<uint32_t>(rate));
    }
    m_prefillTarget = std::min(m_prefillTarget, ringSize / (highRate ? 2 : 4));
    m_prefillComplete = false;

    DIRETTA_LOG("Ring PCM: " << rate << "Hz " << channels << "ch "
                << direttaBps << "bps, buffer=" << ringSize
                << ", bytesPerBuffer=" << bytesPerBuffer
                << ", prefill=" << m_prefillTarget);
}

void DirettaSync::configureRingDSD(uint32_t byteRate, int channels) {
    std::lock_guard<std::mutex> lock(m_configMutex);
    ReconfigureGuard guard(*this);

    m_isDsdMode.store(true, std::memory_order_release);
    m_isDoPMode.store(false, std::memory_order_release);
    m_need24BitPack.store(false, std::memory_order_release);
    m_need16To32Upsample.store(false, std::memory_order_release);
    m_need16To24Upsample.store(false, std::memory_order_release);
    m_need32To16Truncate.store(false, std::memory_order_release);
    m_channels.store(channels, std::memory_order_release);
    m_sampleRate.store(static_cast<int>(byteRate * 8), std::memory_order_release);
    m_bytesPerSample.store(1, std::memory_order_release);
    m_isLowBitrate.store(false, std::memory_order_release);
    // DSD always uses DSD_BUFFER_SECONDS regardless of source type
    m_isRemoteStream.store(false, std::memory_order_release);

    // Increment format generation to invalidate cached values in sendAudio
    m_formatGeneration.fetch_add(1, std::memory_order_release);
    // C1: Also increment consumer generation for getNewStream
    m_consumerStateGen.fetch_add(1, std::memory_order_release);

    uint32_t bytesPerSecond = byteRate * channels;
    float dsdBufSec = (m_config.dsdBufferSeconds > 0)
        ? m_config.dsdBufferSeconds
        : DirettaBuffer::DSD_BUFFER_SECONDS;
    size_t ringSize = DirettaBuffer::calculateBufferSize(bytesPerSecond, dsdBufSec);

    m_ringBuffer.resize(ringSize, 0x69);  // DSD silence
    ringSize = m_ringBuffer.size();

    // Calculate bytesPerBuffer to match DirettaCycleCalculator
    // SDK's m_effectiveMTU already accounts for IP/UDP headers, only Diretta overhead (~3 bytes)
    // Tested by Hoorna: OVERHEAD=3 works at MTU 1500
    constexpr int OVERHEAD = 3;
    int efficientMTU = static_cast<int>(m_effectiveMTU) - OVERHEAD;
    if (efficientMTU < 64) efficientMTU = 1497;  // Fallback (1500 - 3)

    size_t blockSize = 4 * channels;
    size_t bytesPerBuffer = (efficientMTU / blockSize) * blockSize;
    if (bytesPerBuffer < 64) bytesPerBuffer = 64;

    // For low DSD rates where 1ms fits in MTU, use 1ms buffers
    uint32_t inputBytesPerMs = (byteRate / 1000) * channels;
    size_t bytesPerMsAligned = ((inputBytesPerMs + blockSize - 1) / blockSize) * blockSize;
    if (bytesPerMsAligned <= static_cast<size_t>(efficientMTU)) {
        bytesPerBuffer = bytesPerMsAligned;
        DIRETTA_LOG("DSD buffer (1ms): " << bytesPerBuffer << " bytes");
    } else {
        DIRETTA_LOG("DSD buffer (MTU): " << bytesPerBuffer << " bytes");
    }

    m_bytesPerBuffer.store(static_cast<int>(bytesPerBuffer), std::memory_order_release);
    m_bytesPerFrame.store(0, std::memory_order_release);
    m_framesPerBufferRemainder.store(0, std::memory_order_release);
    resetStreamStats();
    m_framesPerBufferAccumulator.store(0, std::memory_order_release);

    if (m_config.dsdPrefillMs > 0) {
        m_prefillTarget = (static_cast<size_t>(bytesPerSecond) * m_config.dsdPrefillMs) / 1000;
        m_prefillTarget = std::max(m_prefillTarget, DirettaBuffer::MIN_PREFILL_BYTES);
    } else {
        m_prefillTarget = DirettaBuffer::calculatePrefill(bytesPerSecond, true, false);
    }
    m_prefillTarget = std::min(m_prefillTarget, ringSize / 4);
    m_prefillComplete = false;

    DIRETTA_LOG("Ring DSD: byteRate=" << byteRate << " ch=" << channels
                << " buffer=" << ringSize << " bytesPerBuffer=" << bytesPerBuffer
                << " prefill=" << m_prefillTarget);
}

//=============================================================================
// Playback Control
//=============================================================================

bool DirettaSync::startPlayback() {
    std::lock_guard<std::recursive_mutex> lifecycleLock(m_lifecycleMutex);
    if (!m_open) return false;
    if (m_playing && !m_paused) return true;

    if (m_paused) {
        resumePlayback();
        return true;
    }

    play();
    m_playing = true;
    m_paused = false;
    return true;
}

void DirettaSync::stopPlayback(bool immediate) {
    // Signal any running open() to abort early
    m_openAbortRequested.store(true, std::memory_order_release);
    m_transitionWakeup.store(true, std::memory_order_release);
    m_transitionCv.notify_all();

    std::lock_guard<std::recursive_mutex> lifecycleLock(m_lifecycleMutex);
    m_openAbortRequested.store(false, std::memory_order_release);

    // Log accumulated underruns at session end
    uint32_t underruns = m_underrunCount.exchange(0, std::memory_order_relaxed);
    if (underruns > 0) {
        std::cerr << "[DirettaSync] Session had " << underruns << " underrun(s)" << std::endl;
    }

    if (!m_playing) return;

    if (!immediate) {
        playOutShutdownSilence(m_isDsdMode.load(std::memory_order_acquire) ? 50 : 20, 150);
    }

    stop();
    m_playing = false;
    m_paused = false;
}

void DirettaSync::pausePlayback() {
    std::lock_guard<std::recursive_mutex> lifecycleLock(m_lifecycleMutex);
    if (!m_playing || m_paused) return;

    // Fade out (PCM), then hold silence and stop the SDK — but KEEP the ring:
    // it holds the music right after the pause point, and resume must start
    // from there. Dropping it here (and again in resumePlayback) skipped
    // forward by the buffered audio on every pause (v2.5.31, same fix as
    // slim2diretta v1.4.37, reported there by Viking). m_paused is set as soon
    // as the worker is on silence: getNewStream() then holds silence without
    // popping, so a late callback before stop() takes effect can no longer
    // replay music at full level (the reason the ring used to be dropped).
    requestShutdownSilence(m_isDsdMode.load(std::memory_order_acquire) ? 30 : 10);
    const int requested = m_silenceBuffersRemaining.load(std::memory_order_acquire);
    auto start = std::chrono::steady_clock::now();
    while (m_silenceBuffersRemaining.load(std::memory_order_acquire) >= requested &&
           std::chrono::steady_clock::now() - start < std::chrono::milliseconds(80)) {
        std::this_thread::yield();
    }
    m_paused = true;
    m_silenceBuffersRemaining = 0;

    stop();
}

// Empty the ring and restart the prefill for a same-format restart (seek,
// resume, quick resume). Keeps the S24 alignment hint: clear() forgets it and
// only open() re-sets it, so a 24-bit track would otherwise fall back to
// sample sniffing after every restart.
void DirettaSync::resetRingForRestart() {
    DirettaRingBuffer::S24PackMode hint = m_ringBuffer.getS24Hint();
    m_ringBuffer.clear();
    if (hint != DirettaRingBuffer::S24PackMode::Unknown) m_ringBuffer.setS24PackModeHint(hint);
    m_prefillComplete = false;
}

void DirettaSync::flushForSeek() {
    std::lock_guard<std::recursive_mutex> lifecycleLock(m_lifecycleMutex);
    if (!m_playing || !m_open) return;

    // Seek while paused: the ring is kept across a pause (v2.5.31), so drop the
    // old position now — the SDK is stopped, no fade needed — or resume would
    // play it before the new one.
    if (m_paused) {
        std::lock_guard<std::mutex> lock(m_configMutex);
        ReconfigureGuard guard(*this);
        resetRingForRestart();
        m_rebuffering.store(false, std::memory_order_relaxed);
        m_postReconnectRebuffering.store(false, std::memory_order_relaxed);
        LOG_INFO("[DirettaSync] Seek while paused: buffered audio dropped");
        return;
    }

    size_t dropped = m_ringBuffer.getAvailable();

    // PCM: fade the old position out before dropping it, like a Stop (we are
    // the producer thread, nothing is pushed meanwhile). The few silence
    // buffers leave the ring time to be dropped before the count runs out.
    // DSD/DoP cannot be faded: dropped at once, as before.
    if (!m_isDsdMode.load(std::memory_order_acquire) && !m_isDoPMode.load(std::memory_order_acquire)) {
        constexpr int SEEK_SILENCE_BUFFERS = 5;
        playOutShutdownSilence(SEEK_SILENCE_BUFFERS, 60);
    }

    {
        std::lock_guard<std::mutex> lock(m_configMutex);
        ReconfigureGuard guard(*this);   // worker is out of the ring while we clear it
        resetRingForRestart();
        m_rebuffering.store(false, std::memory_order_relaxed);
        m_postReconnectRebuffering.store(false, std::memory_order_relaxed);
        // m_postOnlineDelayDone stays true: the DAC is locked, no stabilization needed
        m_silenceBuffersRemaining = 0;   // the prefill silence takes over
        m_draining = false;
        // The new position starts in the middle of the music (ARM also
        // restarts a ramp the previous seek may have left half-way)
        m_fadeInRequest.store(FADE_ARM, std::memory_order_release);
    }
    LOG_INFO("[DirettaSync] Seek: dropped " << dropped << " buffered bytes, prefill restarted");
}

void DirettaSync::resumePlayback() {
    std::lock_guard<std::recursive_mutex> lifecycleLock(m_lifecycleMutex);
    if (!m_paused) return;

    DIRETTA_LOG("Resuming from pause...");

    // Reset flags set during pausePlayback()
    m_draining = false;
    m_stopRequested = false;
    m_silenceBuffersRemaining = 0;

    // Keep the ring (it holds the music from the pause point on, see
    // pausePlayback). Only re-arm the prefill if it no longer covers it.
    if (m_ringBuffer.getAvailable() < m_prefillTarget) {
        m_prefillComplete = false;
    }
    m_fadeInRequest.store(FADE_ARM, std::memory_order_release);  // resumes in the middle of the music

    play();
    m_paused = false;     // getNewStream() holds silence until this is cleared
    m_playing = true;

    DIRETTA_LOG("Resumed from the pause point");
}

void DirettaSync::sendPreTransitionSilence() {
    // Pre-transition silence disabled - was causing issues during format switching
    // The stopPlayback() silence mechanism handles this case adequately
}

//=============================================================================
// Audio Data (Push Interface)
//=============================================================================

size_t DirettaSync::sendAudio(const uint8_t* data, size_t numSamples) {
    if (m_draining.load(std::memory_order_acquire)) return 0;
    if (m_stopRequested.load(std::memory_order_acquire)) return 0;
    bool online = is_online();
    if (!online) {
        if (!m_onlineTimeoutOccurred.load(std::memory_order_acquire)) return 0;
        // Recovery: timeout occurred and target not yet online.
        // Fill the ring so getNewStream() can send real audio → target goes online.
    } else if (m_onlineTimeoutOccurred.load(std::memory_order_relaxed)) {
        m_onlineTimeoutOccurred.store(false, std::memory_order_relaxed);
    }

    RingAccessGuard ringGuard(m_ringUsers, m_reconfiguring);
    if (!ringGuard.active()) return 0;

    // Generation counter optimization: single atomic load vs 5-6 loads
    // Only reload format atomics when format has actually changed
    uint32_t gen = m_formatGeneration.load(std::memory_order_acquire);
    if (gen != m_cachedFormatGen) {
        m_cachedDsdMode = m_isDsdMode.load(std::memory_order_acquire);
        m_cachedDoPMode = m_isDoPMode.load(std::memory_order_acquire);
        m_cachedPack24bit = m_need24BitPack.load(std::memory_order_acquire);
        m_cachedUpsample16to32 = m_need16To32Upsample.load(std::memory_order_acquire);
        m_cachedUpsample16to24 = m_need16To24Upsample.load(std::memory_order_acquire);
        m_cachedTruncate32to16 = m_need32To16Truncate.load(std::memory_order_acquire);
        m_cachedChannels = m_channels.load(std::memory_order_acquire);
        m_cachedBytesPerSample = m_bytesPerSample.load(std::memory_order_acquire);
        m_cachedDsdConversionMode = m_dsdConversionMode.load(std::memory_order_acquire);
        m_cachedFormatGen = gen;
    }

    // Use cached values (no atomic loads in hot path)
    bool doPMode = m_cachedDoPMode;
    bool dsdMode = m_cachedDsdMode;
    bool pack24bit = m_cachedPack24bit;
    bool upsample16to32 = m_cachedUpsample16to32;
    bool upsample16to24 = m_cachedUpsample16to24;
    bool truncate32to16 = m_cachedTruncate32to16;
    int numChannels = m_cachedChannels;
    int bytesPerSample = m_cachedBytesPerSample;

    size_t written = 0;
    size_t totalBytes;
    const char* formatLabel;

    if (doPMode) {
        // DoP: DSD planar data encoded as 24-bit PCM frames with alternating markers
        // numSamples encoding from AudioEngine: numSamples = (totalBytes * 8) / channels
        totalBytes = (numSamples * static_cast<size_t>(numChannels)) / 8;

        bool dopBitReverse = g_dopMsb;
        // bytesPerSample is this track's negotiated DoP word size (3 or 4,
        // see configureRingPCM()'s DoP branch) — already cached above, no
        // extra atomic load needed.
        written = m_ringBuffer.pushDSDToDoP(data, totalBytes, numChannels, dopBitReverse, bytesPerSample);

        // Debug: log first few DoP pushes for diagnosis (show raw input bytes before encoding)
        if (g_verbose && m_pushCount.load(std::memory_order_relaxed) < 3 && written > 0) {
            size_t perCh = totalBytes / static_cast<size_t>(numChannels);
            std::cout << "[DirettaSync] DoP push #" << (m_pushCount.load() + 1)
                      << " in=" << totalBytes << "B out=" << written
                      << " bitrev=" << (dopBitReverse ? "yes" : "no") << std::endl;
            std::cout << "[DirettaSync]   L raw[0..3]: ";
            for (size_t i = 0; i < 4 && i < perCh; i++) printf("%02X ", data[i]);
            printf("\n");
            std::cout << "[DirettaSync]   R raw[0..3]: ";
            for (size_t i = 0; i < 4 && i < perCh; i++) printf("%02X ", data[perCh + i]);
            printf("\n");
        }
        formatLabel = "DoP";

    } else if (dsdMode) {
        // DSD: numSamples encoding from AudioEngine
        // numSamples = (totalBytes * 8) / channels
        // Reverse: totalBytes = numSamples * channels / 8
        totalBytes = (numSamples * numChannels) / 8;

        // Use optimized path with cached conversion mode (no per-iteration branching)
        written = m_ringBuffer.pushDSDPlanarOptimized(
            data, totalBytes, numChannels, m_cachedDsdConversionMode);
        formatLabel = "DSD";

    } else if (pack24bit) {
        // PCM 24-bit: numSamples is sample count
        size_t bytesPerFrame = 4 * numChannels;  // S24_P32
        totalBytes = numSamples * bytesPerFrame;

        written = m_ringBuffer.push24BitPacked(data, totalBytes, numChannels);
        formatLabel = "PCM24";

    } else if (upsample16to32) {
        // PCM 16->32
        size_t bytesPerFrame = 2 * numChannels;
        totalBytes = numSamples * bytesPerFrame;

        written = m_ringBuffer.push16To32(data, totalBytes, numChannels);
        formatLabel = "PCM16->32";

    } else if (upsample16to24) {
        // PCM 16->24 (sink only supports 24-bit, not 32-bit)
        size_t bytesPerFrame = 2 * numChannels;
        totalBytes = numSamples * bytesPerFrame;

        written = m_ringBuffer.push16To24(data, totalBytes, numChannels);
        formatLabel = "PCM16->24";

    } else if (truncate32to16) {
        // PCM 24/32 (S32 container) -> 16 (sink only supports 16-bit)
        size_t bytesPerFrame = 4 * numChannels;
        totalBytes = numSamples * bytesPerFrame;

        written = m_ringBuffer.push32To16(data, totalBytes, numChannels);
        formatLabel = "PCM32->16";

    } else {
        // PCM direct copy
        size_t bytesPerFrame = static_cast<size_t>(bytesPerSample) * numChannels;
        totalBytes = numSamples * bytesPerFrame;

        written = m_ringBuffer.push(data, totalBytes, bytesPerFrame);
        formatLabel = "PCM";
    }

    // Check prefill completion
    if (written > 0) {
        if (!m_prefillComplete.load(std::memory_order_acquire)) {
            if (m_ringBuffer.getAvailable() >= m_prefillTarget) {
                m_prefillComplete = true;
                DIRETTA_LOG(formatLabel << " prefill complete: " << m_ringBuffer.getAvailable() << " bytes");
            }
        }

        if (g_verbose) {
            int count = m_pushCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (count <= 3 || count % 500 == 0) {
                // A3: Async logging in hot path - avoids cout blocking
                DIRETTA_LOG_ASYNC("sendAudio #" << count << " in=" << totalBytes
                                  << " out=" << written << " avail=" << m_ringBuffer.getAvailable()
                                  << " [" << formatLabel << "]");
            }
        }
    }

    return written;
}

float DirettaSync::getBufferLevel() const {
    RingAccessGuard ringGuard(m_ringUsers, m_reconfiguring);
    if (!ringGuard.active()) return 0.0f;
    size_t size = m_ringBuffer.size();
    if (size == 0) return 0.0f;
    return static_cast<float>(m_ringBuffer.getAvailable()) / static_cast<float>(size);
}

float DirettaSync::getBufferSeconds() const {
    RingAccessGuard ringGuard(m_ringUsers, m_reconfiguring);
    if (!ringGuard.active()) return 0.0f;
    size_t size = m_ringBuffer.size();
    int rate = m_sampleRate.load(std::memory_order_relaxed);
    int channels = m_channels.load(std::memory_order_relaxed);
    int bps = m_bytesPerSample.load(std::memory_order_relaxed);
    if (size == 0 || rate <= 0 || channels <= 0 || bps <= 0) return 0.0f;
    double bytesPerSecond = m_isDsdMode.load(std::memory_order_relaxed)
        ? static_cast<double>(rate) * channels / 8.0
        : static_cast<double>(rate) * channels * bps;
    return static_cast<float>(size / bytesPerSecond);
}

// Nominal time between two getNewStream() calls for a given callback size,
// from the current format — what the cadence statistics compare against.
int64_t DirettaSync::expectedCycleNs(int bytesPerBuffer) const {
    int rate = m_sampleRate.load(std::memory_order_relaxed);
    int channels = m_channels.load(std::memory_order_relaxed);
    int bps = m_bytesPerSample.load(std::memory_order_relaxed);
    if (bytesPerBuffer <= 0 || rate <= 0 || channels <= 0) return 0;
    double bytesPerSecond = m_isDsdMode.load(std::memory_order_relaxed)
        ? static_cast<double>(rate) * channels / 8.0
        : static_cast<double>(rate) * channels * std::max(1, bps);
    return static_cast<int64_t>(1e9 * bytesPerBuffer / bytesPerSecond);
}

void DirettaSync::dumpStats() const {
    std::cerr << "\n════════════════════════════════════════" << std::endl;
    std::cerr << "[DirettaSync] Runtime Statistics" << std::endl;
    std::cerr << "════════════════════════════════════════" << std::endl;

    // Connection state
    std::cerr << "  State:       "
              << (m_playing.load(std::memory_order_relaxed) ? "PLAYING" :
                  m_paused.load(std::memory_order_relaxed) ? "PAUSED" :
                  m_open.load(std::memory_order_relaxed) ? "OPEN" : "STOPPED")
              << std::endl;

    // Format
    const auto& fmt = m_currentFormat;
    if (m_open.load(std::memory_order_relaxed)) {
        std::cerr << "  Format:      " << fmt.sampleRate << "Hz/"
                  << fmt.bitDepth << "bit/" << fmt.channels << "ch "
                  << (fmt.isDSD ? "DSD" : "PCM") << std::endl;
    }

    // Buffer
    size_t ringSize = m_ringBuffer.size();
    size_t avail = m_ringBuffer.getAvailable();
    float fillPct = ringSize > 0 ? (100.0f * avail / ringSize) : 0.0f;
    std::cerr << "  Buffer:      " << avail << "/" << ringSize
              << " bytes (" << std::fixed << std::setprecision(1) << fillPct << "%)"
              << std::endl;
    std::cerr << "  MTU:         " << m_effectiveMTU << std::endl;

    // Counters
    std::cerr << "  Streams:     " << m_streamCount.load(std::memory_order_relaxed) << std::endl;
    std::cerr << "  Pushes:      " << m_pushCount.load(std::memory_order_relaxed) << std::endl;
    std::cerr << "  Underruns:   " << m_underrunCount.load(std::memory_order_relaxed) << std::endl;
    std::cerr << "  Fade-outs:   " << m_fadeOutsCompleted.load(std::memory_order_relaxed) << " complete, "
              << m_fadeOutsSkipped.load(std::memory_order_relaxed) << " skipped; fade-ins: "
              << m_fadeInsCompleted.load(std::memory_order_relaxed) << " (since start)" << std::endl;

    // getNewStream() cadence as seen by the host (the SDK's own view of the
    // link is in its ClockDiff / feedback machinery, not exposed here)
    constexpr auto rx = std::memory_order_relaxed;
    int64_t n = m_streamIntervalCount.load(rx);
    if (n > 0) {
        int64_t expected = expectedCycleNs(m_bytesPerBuffer.load(rx));
        std::cerr << "  Cycle:       expected " << expected / 1000 << "µs, measured mean "
                  << (m_streamIntervalSumNs.load(rx) / n) / 1000 << "µs, min "
                  << m_streamIntervalMinNs.load(rx) / 1000 << "µs, max "
                  << m_streamIntervalMaxNs.load(rx) / 1000 << "µs over " << n << " calls, "
                  << m_streamIntervalLate.load(rx) << " late (>2× expected)" << std::endl;
    }

    std::cerr << "════════════════════════════════════════\n" << std::endl;
}

void DirettaSync::requestPostReconnectRebuffering() {
    m_rebuffering.store(true, std::memory_order_release);
    m_postReconnectRebuffering.store(true, std::memory_order_release);
}

//=============================================================================
// DIRETTA::Sync Overrides
//=============================================================================

bool DirettaSync::getNewStream(diretta_stream& baseStream) {
    // SDK 148 API: Application-managed buffer
    // SDK 148 changed from getNewStream(Stream&) to getNewStream(diretta_stream&)
    // The application must manage memory: allocate buffer, assign to Data.P and Size
    // (Confirmed by Yu Harada: memory management is application's responsibility)

    m_workerActive.store(true, std::memory_order_release);

    // C1: Generation counter optimization for stable state
    // Single atomic load in common case (format rarely changes during playback)
    uint32_t gen = m_consumerStateGen.load(std::memory_order_acquire);
    if (gen != m_cachedConsumerGen) {
        // Cold path: reload stable state values
        m_cachedBytesPerBuffer = m_bytesPerBuffer.load(std::memory_order_acquire);
        m_cachedSilenceByte = m_ringBuffer.silenceByte();
        m_cachedConsumerIsDsd = m_isDsdMode.load(std::memory_order_acquire);
        m_cachedConsumerIsDoP = m_isDoPMode.load(std::memory_order_acquire);
        m_cachedConsumerChannels = m_channels.load(std::memory_order_acquire);
        m_cachedConsumerSampleRate = m_sampleRate.load(std::memory_order_acquire);
        // PCM buffer rounding drift fix values (stable per-track)
        m_cachedBytesPerFrame = m_bytesPerFrame.load(std::memory_order_acquire);
        m_cachedFramesPerBufferRemainder = m_framesPerBufferRemainder.load(std::memory_order_acquire);
        m_cachedExpectedCycleNs = expectedCycleNs(m_cachedBytesPerBuffer);
        m_cachedConsumerGen = gen;
    }

    // Hot path: use cached values
    int currentBytesPerBuffer = m_cachedBytesPerBuffer;
    uint8_t currentSilenceByte = m_cachedSilenceByte;
    bool currentIsDoP = m_cachedConsumerIsDoP;

    // Silence filling: use plain PCM 0x00 in all modes including DoP.
    // The DAC detects DoP markers from the actual audio data stream (first ring pop),
    // which is the same mechanism used when a UPnP source pre-encodes DoP
    // (e.g. MinimServer/Asset UPnP → 176.4kHz PCM with markers → DRUP receives
    // as regular PCM → sends PCM 0x00 silence → DAC detects DoP from data).
    // DoP-specific silence (0x69 + alternating markers) was previously generated
    // here but caused persistent "music + constant hiss" noise for SFORZATO and
    // HOLO Audio DACs despite correct marker alternation — the pre-marker silence
    // phase appears to disturb these DACs' DSD demodulators before real audio starts.
    auto fillSilence = [&](uint8_t* buf, int size) {
        std::memset(buf, currentSilenceByte, size);
    };

    // PCM buffer rounding drift fix: accumulator adjusts buffer size for 44.1k family
    // Uses cached remainder/bytesPerFrame, only accumulator is per-call.
    // DoP mode uses threshold=2000 / add=2 frames so all pops are even-frame counts
    // (176 or 178 at 176.4 kHz). This keeps the ring read position at a 0x05-aligned
    // frame so any silence→ring transition always resumes at a 0x05 DoP marker, giving
    // a clean re-lock point after silence periods (prefill, stabilisation, underrun).
    // Average rate is unchanged: 2 frames / 2000 units == 1 frame / 1000 units.
    if (m_cachedFramesPerBufferRemainder != 0) {
        uint32_t acc = m_framesPerBufferAccumulator.load(std::memory_order_relaxed);
        acc += m_cachedFramesPerBufferRemainder;
        if (currentIsDoP && m_cachedBytesPerFrame > 0) {
            if (acc >= 2000) {
                acc -= 2000;
                currentBytesPerBuffer += 2 * m_cachedBytesPerFrame;
            }
        } else {
            if (acc >= 1000) {
                acc -= 1000;
                currentBytesPerBuffer += m_cachedBytesPerFrame;
            }
        }
        m_framesPerBufferAccumulator.store(acc, std::memory_order_relaxed);
    }

    // SDK 148 WORKAROUND: Use our own buffer instead of Stream::resize()
    // Resize our persistent buffer if needed
    if (m_streamData.size() != static_cast<size_t>(currentBytesPerBuffer)) {
        m_streamData.resize(currentBytesPerBuffer);
    }

    // Directly set the diretta_stream C structure fields
    // The SDK only reads Data.P (pointer) and Size fields
    baseStream.Data.P = m_streamData.data();
    baseStream.Size = currentBytesPerBuffer;

    uint8_t* dest = m_streamData.data();

    RingAccessGuard ringGuard(m_ringUsers, m_reconfiguring);
    if (!ringGuard.active()) {
        fillSilence(dest, currentBytesPerBuffer);
        m_workerActive.store(false, std::memory_order_release);
        return true;
    }

    bool currentIsDsd = m_cachedConsumerIsDsd;
    size_t currentRingSize = m_ringBuffer.size();

    // Pause hold (v2.5.31): the ring is kept across a pause, so nothing may be
    // popped while paused — between the end of the pause fade-out and stop(),
    // and between play() and resumePlayback() clearing m_paused.
    if (m_paused.load(std::memory_order_acquire)) {
        fillSilence(dest, currentBytesPerBuffer);
        m_workerActive.store(false, std::memory_order_release);
        return true;
    }

    // Shutdown silence
    int silenceRemaining = m_silenceBuffersRemaining.load(std::memory_order_acquire);
    if (silenceRemaining > 0) {
        // PCM: the last music buffers go out through a fade-out first, so the
        // silence starts from zero instead of cutting the waveform (click)
        if (fadeOutBuffer(dest, currentBytesPerBuffer)) {
            m_workerActive.store(false, std::memory_order_release);
            return true;
        }
        fillSilence(dest, currentBytesPerBuffer);
        m_silenceBuffersRemaining.fetch_sub(1, std::memory_order_acq_rel);
        m_workerActive.store(false, std::memory_order_release);
        return true;
    }

    // Stop requested
    if (m_stopRequested.load(std::memory_order_acquire)) {
        fillSilence(dest, currentBytesPerBuffer);
        m_workerActive.store(false, std::memory_order_release);
        return true;
    }

    // Prefill not complete
    if (!m_prefillComplete.load(std::memory_order_acquire)) {
        fillSilence(dest, currentBytesPerBuffer);
        m_workerActive.store(false, std::memory_order_release);
        return true;
    }

    // Post-online stabilization
    // Scale stabilization to achieve consistent WARMUP TIME regardless of MTU
    // With small MTU (1500), getNewStream() is called more frequently (shorter cycle time)
    // With large MTU (9000+), calls are less frequent (longer cycle time)
    // We need to scale buffer count to achieve target warmup duration
    if (!m_postOnlineDelayDone.load(std::memory_order_acquire)) {
        int stabilizationTarget = static_cast<int>(DirettaBuffer::POST_ONLINE_SILENCE_BUFFERS);

        // Calculate cycle time based on MTU and data rate for time-based scaling
        int efficientMTU = static_cast<int>(m_effectiveMTU) - 3;
        int currentSampleRate = m_cachedConsumerSampleRate;

        if (currentIsDsd) {
            // Target warmup time scales with DSD rate:
            // DSD64: 50ms, DSD128: 100ms, DSD256: 200ms, DSD512: 400ms
            int dsdMultiplier = currentSampleRate / 2822400;  // DSD64 = 1
            int targetWarmupMs = 50 * std::max(1, dsdMultiplier);  // 50ms baseline

            double bytesPerSecond = static_cast<double>(currentSampleRate) * 2 / 8.0;  // 2ch, 1bit
            // Use actual buffer size for cycle time (not MTU); avoids 10x overcount on 1ms-buffer paths
            double cycleTimeUs = (bytesPerSecond > 0)
                ? (static_cast<double>(currentBytesPerBuffer) / bytesPerSecond) * 1000000.0
                : 1000.0;  // fallback: assume 1ms cycle if rate unknown

            double buffersNeeded = (targetWarmupMs * 1000.0) / cycleTimeUs;
            stabilizationTarget = static_cast<int>(std::ceil(buffersNeeded));
            stabilizationTarget = std::max(50, std::min(stabilizationTarget, 3000));
        } else {
            // PCM (including DoP): Scale stabilization with actual buffer size
            // First connect needs extra time for target clock sync
            int targetWarmupMs = m_isFirstConnect
                ? static_cast<int>(DirettaBuffer::FIRST_CONNECT_STABILIZATION_MS)
                : static_cast<int>(DirettaBuffer::DAC_STABILIZATION_MS);

            int channels = m_channels.load(std::memory_order_acquire);
            int bps = m_bytesPerSample.load(std::memory_order_acquire);
            if (channels <= 0) channels = 2;
            if (bps <= 0) bps = 4;
            double bytesPerSecond = static_cast<double>(currentSampleRate) * channels * bps;
            // Bug fix: was using efficientMTU instead of actual buffer size; for DoP at 176.4kHz
            // that gave cycleTimeUs=1.4µs (wrong) instead of 1ms, causing 3000 buffers of silence
            // (3 seconds) instead of the intended 100ms — enough to prevent DAC DoP lock.
            double cycleTimeUs = (bytesPerSecond > 0)
                ? (static_cast<double>(currentBytesPerBuffer) / bytesPerSecond) * 1000000.0
                : 1000.0;  // fallback: assume 1ms cycle if rate unknown

            double buffersNeeded = (targetWarmupMs * 1000.0) / cycleTimeUs;
            stabilizationTarget = static_cast<int>(std::ceil(buffersNeeded));
            stabilizationTarget = std::max(static_cast<int>(DirettaBuffer::POST_ONLINE_SILENCE_BUFFERS),
                                           std::min(stabilizationTarget, 3000));
        }

        int count = m_stabilizationCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count >= stabilizationTarget) {
            m_postOnlineDelayDone = true;
            m_stabilizationCount.store(0, std::memory_order_relaxed);
            if (m_isFirstConnect) {
                m_isFirstConnect = false;
                DIRETTA_LOG("First connect stabilization complete (" << count << " buffers)");
            } else {
                DIRETTA_LOG("Post-online stabilization complete (" << count << " buffers)");
            }
        }
        fillSilence(dest, currentBytesPerBuffer);
        m_workerActive.store(false, std::memory_order_release);
        return true;
    }

    // Single writer: plain load/store instead of a locked RMW every cycle
    int count = m_streamCount.load(std::memory_order_relaxed) + 1;
    m_streamCount.store(count, std::memory_order_relaxed);
    size_t avail = m_ringBuffer.getAvailable();

    // Call-interval statistics (steady_clock is a vDSO read, ~20 ns)
    {
        int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        constexpr auto rx = std::memory_order_relaxed;
        int64_t last = m_streamLastNs.load(rx);
        if (last != 0) {
            int64_t d = nowNs - last;
            int64_t n = m_streamIntervalCount.load(rx);
            if (n == 0 || d < m_streamIntervalMinNs.load(rx)) m_streamIntervalMinNs.store(d, rx);
            if (d > m_streamIntervalMaxNs.load(rx)) m_streamIntervalMaxNs.store(d, rx);
            m_streamIntervalSumNs.store(m_streamIntervalSumNs.load(rx) + d, rx);
            m_streamIntervalCount.store(n + 1, rx);
            int64_t expected = m_cachedExpectedCycleNs;
            if (expected > 0 && d > 2 * expected) {
                m_streamIntervalLate.store(m_streamIntervalLate.load(rx) + 1, rx);
            }
        }
        m_streamLastNs.store(nowNs, rx);
    }

    if (g_verbose && (count <= 5 || count % 5000 == 0)) {
        float fillPct = (currentRingSize > 0) ? (100.0f * avail / currentRingSize) : 0.0f;
        // A3: Async logging in hot path - avoids cout blocking in Diretta callback
        DIRETTA_LOG_ASYNC("getNewStream #" << count << " bpb=" << currentBytesPerBuffer
                          << " avail=" << avail << " (" << std::fixed << std::setprecision(1)
                          << fillPct << "%) " << (currentIsDsd ? "[DSD]" : "[PCM]"));
    }

    // Rebuffering: hold silence until buffer recovers to threshold
    // Prevents stuttering ("CD skip" effect) when small data bursts trickle in
    // during a network stall — accumulates data for a clean resumption
    // Remote streams and post-reconnect use a higher threshold (50%) for resilience
    if (m_rebuffering.load(std::memory_order_acquire)) {
        bool postReconnect = m_postReconnectRebuffering.load(std::memory_order_relaxed);
        float thresholdPct = (postReconnect || m_isRemoteStream.load(std::memory_order_relaxed))
            ? DirettaBuffer::REBUFFER_THRESHOLD_REMOTE_PCT
            : DirettaBuffer::REBUFFER_THRESHOLD_PCT;
        size_t threshold = static_cast<size_t>(currentRingSize * thresholdPct);
        if (avail >= threshold) {
            m_postReconnectRebuffering.store(false, std::memory_order_relaxed);
            m_rebuffering.store(false, std::memory_order_release);
            // No iostream here (RT thread): hand the event to the decode thread
            m_rtRebufferAvail.store(avail, std::memory_order_relaxed);
            m_rtRebufferThreshold.store(threshold, std::memory_order_relaxed);
            m_rtRebufferPostReconnect.store(postReconnect, std::memory_order_relaxed);
            m_rtEvents.fetch_or(RT_EVENT_REBUFFER_COMPLETE, std::memory_order_release);
            // The music comes back mid-waveform: fade it in
            m_fadeInFramesTotal = PcmFade::fadeFramesForRate(m_cachedConsumerSampleRate);
            m_fadeInFramesRemaining = m_fadeInFramesTotal;
            // Fall through to normal pop below
        } else {
            fillSilence(dest, currentBytesPerBuffer);
            m_workerActive.store(false, std::memory_order_release);
            return true;
        }
    }

    // Underrun detection — enter rebuffering mode for clean silence
    if (avail < static_cast<size_t>(currentBytesPerBuffer)) {
        m_underrunCount.fetch_add(1, std::memory_order_relaxed);
        if (!m_rebuffering.load(std::memory_order_relaxed)) {
            m_rebuffering.store(true, std::memory_order_release);
            m_rtUnderrunAvail.store(avail, std::memory_order_relaxed);
            m_rtEvents.fetch_or(RT_EVENT_UNDERRUN, std::memory_order_release);
        }
        fillSilence(dest, currentBytesPerBuffer);
        m_workerActive.store(false, std::memory_order_release);
        return true;
    }

    // Pop from ring buffer directly into SDK stream
    m_ringBuffer.pop(dest, currentBytesPerBuffer);

    // Fade-in: requested by seek/resume/open (picked up here, on the first
    // music buffer — the prefill can complete within one cycle, so its silence
    // branch may never run), or armed above at the end of a rebuffering
    if (m_fadeInRequest.load(std::memory_order_relaxed) != 0 || m_fadeInFramesRemaining != 0) {
        fadeInBuffer(dest, currentBytesPerBuffer);
    }

    // Diagnostic: log first 5 pops in DoP mode so we can verify marker bytes and DSD content.
    // v2.5.24 (hoorna/Alfred): this used to hardcode a 6-byte stereo frame
    // (3 bytes/word), so the decoded lines were garbage for the new 32-bit
    // DoP path — the raw hex above it was always correct, only the decode
    // was wrong. Walks wordBytes/channels generically now; every channel's
    // word shares the same marker (set once per PCM frame in
    // pushDSDToDoP()), so it's only printed once per frame.
    if (g_verbose && currentIsDoP) {
        int popIdx = m_popCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (popIdx <= 5) {
            int show = std::min(currentBytesPerBuffer, 12);
            std::cout << "[DoP POP #" << popIdx << "] bytes=" << currentBytesPerBuffer
                      << " first " << show << "B: ";
            for (int i = 0; i < show; i++) printf("%02X ", dest[i]);
            printf("\n");
            int channels = m_cachedConsumerChannels;
            int frameBytes = m_cachedBytesPerFrame;
            int wordBytes = (channels > 0 && frameBytes > 0) ? frameBytes / channels : 0;
            if (channels > 0 && wordBytes >= 3) {
                for (int f = 0; f * frameBytes < currentBytesPerBuffer && f < 2; f++) {
                    const uint8_t* fr = dest + f * frameBytes;
                    printf("  Frame%d:", f);
                    for (int ch = 0; ch < channels; ch++) {
                        const uint8_t* w = fr + ch * wordBytes;
                        // Marker is the top byte, the two DSD bytes sit just below it
                        // (any padding, for a word wider than 3 bytes, is below those).
                        printf(" ch%d=[%02X,%02X]", ch, w[wordBytes - 2], w[wordBytes - 3]);
                    }
                    printf(" marker=%02X\n", fr[wordBytes - 1]);
                }
            }
        }
    }

    // G1: Signal producer that space is now available — only if it is
    // actually waiting (DSD path); the PCM producer never waits, so the
    // mutex/condvar are not even touched in the common case.
    // try_lock keeps the time-critical consumer from ever blocking.
    if (m_producerWaiting.load(std::memory_order_acquire) && m_flowMutex.try_lock()) {
        m_flowMutex.unlock();
        m_spaceAvailable.notify_one();
    }

    m_workerActive.store(false, std::memory_order_release);
    return true;
}

bool DirettaSync::startSyncWorker() {
    std::lock_guard<std::mutex> lock(m_workerMutex);

    DIRETTA_LOG("startSyncWorker (running=" << m_running.load() << ")");

    if (m_running.load() && m_workerThread.joinable()) {
        DIRETTA_LOG("Worker already running");
        return true;
    }

    if (m_workerThread.joinable()) {
        joinWorkerWithTimeout(1000);
    }

    m_running = true;
    m_stopRequested = false;

    m_workerThread = std::thread([this]() {
        // F1: Elevate worker thread priority for reduced jitter
        // SCHED_FIFO priority 50 (mid-range real-time) - requires root/CAP_SYS_NICE
        setRealtimePriority(g_rtPriority);

        // Pin worker thread to cpuAudio core(s) (belt and suspenders with SDK cpuMain
        // which doesn't always work, e.g., on RPi 4). Supports multiple cores —
        // kernel scheduler may move the thread within the set.
        auto workerCores = parseCoreListStr(m_config.cpuAudio);
        if (!workerCores.empty()) {
            cpu_set_t cpuset;
            CPU_ZERO(&cpuset);
            for (int core : workerCores) CPU_SET(core, &cpuset);
            if (pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset) == 0) {
                std::ostringstream oss;
                for (size_t i = 0; i < workerCores.size(); i++) {
                    if (i > 0) oss << ",";
                    oss << workerCores[i];
                }
                std::cout << "[DirettaSync] Worker thread pinned to CPU core(s) "
                          << oss.str() << std::endl;
            } else {
                std::cerr << "[DirettaSync] WARNING: Failed to pin worker to cores "
                          << m_config.cpuAudio << std::endl;
            }
        }

        while (m_running.load(std::memory_order_acquire)) {
            if (!syncWorker()) {
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
        }
    });

    return true;
}

//=============================================================================
// Internal Helpers
//=============================================================================

void DirettaSync::beginReconfigure() {
    m_reconfiguring.store(true, std::memory_order_release);
    while (m_ringUsers.load(std::memory_order_acquire) > 0) {
        std::this_thread::yield();
    }
}

void DirettaSync::endReconfigure() {
    m_reconfiguring.store(false, std::memory_order_release);
}

void DirettaSync::shutdownWorker() {
    m_stopRequested = true;
    joinWorkerWithTimeout(1000);
}

bool DirettaSync::joinWorkerWithTimeout(int timeoutMs) {
    m_running = false;

    // Wait for worker to exit syncWorker() with timeout
    int waitCount = 0;
    int maxWaits = timeoutMs / 10;
    while (m_workerActive.load(std::memory_order_acquire) && waitCount < maxWaits) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        waitCount++;
    }

    if (m_workerActive.load(std::memory_order_acquire)) {
        std::cerr << "[DirettaSync] WARNING: Worker thread did not exit within "
                  << timeoutMs << "ms" << std::endl;
    }

    std::lock_guard<std::mutex> lock(m_workerMutex);
    if (m_workerThread.joinable()) {
        m_workerThread.join();
    }

    return !m_workerActive.load(std::memory_order_acquire);
}

// PCM fades (PcmFade.h), callback thread only, out of line.
// Layout of a callback buffer, false when it cannot be scaled: DSD, DoP, or
// not whole frames of 16/24/32-bit samples.
bool DirettaSync::pcmFadeLayout(int bytes, int& channels, int& bytesPerSample, size_t& frames) const {
    if (m_cachedConsumerIsDsd || m_cachedConsumerIsDoP) return false;
    channels = m_cachedConsumerChannels;
    int bytesPerFrame = m_cachedBytesPerFrame;
    if (channels <= 0 || bytesPerFrame <= 0 || bytes <= 0 || bytes % bytesPerFrame != 0) return false;
    bytesPerSample = bytesPerFrame / channels;
    frames = static_cast<size_t>(bytes / bytesPerFrame);
    return bytesPerSample >= 2 && bytesPerSample <= 4;
}

// Shutdown silence pending: pops the next music buffer through the fade-out.
// False once the ramp is over, or when there is nothing to fade (nothing was
// playing, ring dry, format that cannot be scaled): the caller sends silence.
bool DirettaSync::fadeOutBuffer(uint8_t* dest, int bytes) {
    if (m_fadeOutRequest.exchange(0, std::memory_order_acq_rel) == FADE_ARM) {
        m_fadeOutFramesTotal = PcmFade::fadeFramesForRate(m_cachedConsumerSampleRate);
        m_fadeOutFramesRemaining = m_fadeOutFramesTotal;
    }
    if (m_fadeOutFramesRemaining == 0) return false;

    int channels = 0, bytesPerSample = 0;
    size_t frames = 0;
    bool playing = pcmFadeLayout(bytes, channels, bytesPerSample, frames) &&
                   !m_stopRequested.load(std::memory_order_acquire) &&
                   m_prefillComplete.load(std::memory_order_acquire) &&
                   m_postOnlineDelayDone.load(std::memory_order_acquire) &&
                   !m_rebuffering.load(std::memory_order_acquire) &&
                   m_ringBuffer.getAvailable() >= static_cast<size_t>(bytes);
    if (playing) {
        m_ringBuffer.pop(dest, bytes);
        // DoP pre-encoded by the server must not be scaled: leave it to the silence
        bool firstBuffer = (m_fadeOutFramesRemaining == m_fadeOutFramesTotal);
        if (!(firstBuffer && PcmFade::looksLikeDoP(dest, frames, channels, bytesPerSample))) {
            PcmFade::applyFadeOut(dest, frames, channels, bytesPerSample,
                                  m_fadeOutFramesRemaining, m_fadeOutFramesTotal);
            if (m_fadeOutFramesRemaining == 0) {
                m_fadeOutsCompleted.fetch_add(1, std::memory_order_relaxed);
            }
            return true;
        }
    }
    m_fadeOutFramesRemaining = 0;
    m_fadeOutsSkipped.fetch_add(1, std::memory_order_relaxed);
    return false;
}

// Music buffer just popped: picks up a fade-in request and runs the ramp
void DirettaSync::fadeInBuffer(uint8_t* dest, int bytes) {
    uint32_t request = m_fadeInRequest.exchange(0, std::memory_order_acq_rel);
    if (request == FADE_CANCEL) {
        m_fadeInFramesRemaining = 0;
        return;
    }
    if (request == FADE_ARM) {
        m_fadeInFramesTotal = PcmFade::fadeFramesForRate(m_cachedConsumerSampleRate);
        m_fadeInFramesRemaining = m_fadeInFramesTotal;
    }
    if (m_fadeInFramesRemaining == 0) return;

    int channels = 0, bytesPerSample = 0;
    size_t frames = 0;
    bool firstBuffer = (m_fadeInFramesRemaining == m_fadeInFramesTotal);
    if (!pcmFadeLayout(bytes, channels, bytesPerSample, frames) ||
        (firstBuffer && PcmFade::looksLikeDoP(dest, frames, channels, bytesPerSample))) {
        m_fadeInFramesRemaining = 0;   // cannot be scaled (DoP pre-encoded by the server included)
        return;
    }
    PcmFade::applyFadeIn(dest, frames, channels, bytesPerSample,
                         m_fadeInFramesRemaining, m_fadeInFramesTotal);
    if (m_fadeInFramesRemaining == 0) {
        m_fadeInsCompleted.fetch_add(1, std::memory_order_relaxed);
    }
}

// Empties the ring with the worker fenced out; the prefill restarts
void DirettaSync::dropRing() {
    std::lock_guard<std::mutex> lock(m_configMutex);
    ReconfigureGuard guard(*this);
    resetRingForRestart();
}

// Shutdown silence, played out: PCM fade-out, then `buffers` of silence. The
// ring is dropped as soon as the worker is on silence. It used to stay full of
// music, which the worker popped again, at full level, if a callback came in
// after the count had run out and before stop() took effect; every restart
// path throws that content away anyway (open(), resumePlayback()).
void DirettaSync::playOutShutdownSilence(int buffers, int timeoutMs) {
    requestShutdownSilence(buffers);
    const int requested = m_silenceBuffersRemaining.load(std::memory_order_acquire);
    bool ringDropped = false;

    auto start = std::chrono::steady_clock::now();
    for (;;) {
        int remaining = m_silenceBuffersRemaining.load(std::memory_order_acquire);
        if (!ringDropped && remaining < requested) {   // first silence buffer sent: the ramp is over
            dropRing();
            ringDropped = true;
        }
        if (remaining <= 0) break;
        if (std::chrono::steady_clock::now() - start > std::chrono::milliseconds(timeoutMs)) {
            DIRETTA_LOG("Silence timeout");
            break;
        }
        std::this_thread::yield();
    }
    if (!ringDropped) dropRing();   // worker not running
}

void DirettaSync::requestShutdownSilence(int buffers) {
    // N7: Scale silence buffers with DSD rate for consistent flush timing
    // Higher DSD rates have deeper pipelines requiring more buffers
    int scaledBuffers = buffers;
    if (m_isDsdMode.load(std::memory_order_relaxed)) {
        int sampleRate = m_sampleRate.load(std::memory_order_relaxed);
        int dsdMultiplier = sampleRate / 2822400;  // DSD64=1, DSD512=8
        scaledBuffers = buffers * std::max(1, dsdMultiplier);
    }

    // Fade-out before the silence. Stored before the silence count:
    // getNewStream() reads it once it sees the count.
    m_fadeOutRequest.store(FADE_ARM, std::memory_order_release);

    m_silenceBuffersRemaining = scaledBuffers;
    m_draining = true;
    DIRETTA_LOG("Requested " << scaledBuffers << " shutdown silence buffers"
                << (scaledBuffers != buffers ? " (scaled from " + std::to_string(buffers) + ")" : ""));
}

bool DirettaSync::waitForOnline(unsigned int timeoutMs) {
    auto start = std::chrono::steady_clock::now();
    auto timeout = std::chrono::milliseconds(timeoutMs);

    while (!is_online()) {
        if (std::chrono::steady_clock::now() - start > timeout) {
            DIRETTA_LOG("Online timeout");
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    DIRETTA_LOG("Online after " << elapsed << "ms");
    return true;
}

void DirettaSync::applyTransferMode(DirettaTransferMode mode, ACQUA::Clock cycleTime) {
    // Resolve AUTO mode
    DirettaTransferMode effectiveMode = mode;
    if (mode == DirettaTransferMode::AUTO) {
        if (m_isLowBitrate.load(std::memory_order_acquire) ||
            m_isDsdMode.load(std::memory_order_acquire)) {
            effectiveMode = DirettaTransferMode::VAR_AUTO;
        } else {
            effectiveMode = DirettaTransferMode::VAR_MAX;
        }
    }

    // TargetProfile path: use ProfileMaker for target-adaptive profile
    if (m_config.targetProfileLimitTime > 0) {
        ACQUA::Clock limitCycle = ACQUA::Clock::MicroSeconds(m_config.targetProfileLimitTime);
        auto pm = getProfileMaker(limitCycle);

        switch (effectiveMode) {
            case DirettaTransferMode::FIX_AUTO:
                DIRETTA_LOG("Using TargetProfile FixAuto (limit=" << m_config.targetProfileLimitTime << "us)");
                pm.configTransferFixAuto(cycleTime);
                break;
            case DirettaTransferMode::VAR_PRIO_TIME:
                DIRETTA_LOG("Using TargetProfile VarPrioTime (limit=" << m_config.targetProfileLimitTime << "Hz)");
                pm.configTransferVarPrioTime(m_config.varPrioTime);
                break;
            case DirettaTransferMode::RANDOM: {
                ACQUA::Clock minCycle = (m_config.cycleMinTime > 0)
                    ? ACQUA::Clock::MicroSeconds(m_config.cycleMinTime)
                    : ACQUA::Clock::MicroSeconds(333);
                DIRETTA_LOG("Using TargetProfile Random (limit=" << m_config.targetProfileLimitTime
                            << "us, min=" << m_config.cycleMinTime << "us)");
                pm.configTransferRandom(minCycle, cycleTime, 1);
                break;
            }
            case DirettaTransferMode::VAR_MAX:
                DIRETTA_LOG("Using TargetProfile VarMax (limit=" << m_config.targetProfileLimitTime << "us)");
                pm.configTransferSizeMax();
                break;
            case DirettaTransferMode::VAR_AUTO:
            default:
                DIRETTA_LOG("Using TargetProfile VarAuto (limit=" << m_config.targetProfileLimitTime << "us)");
                pm.configTransferVarAuto(cycleTime);
                break;
        }

        setConfigTransfer(static_cast<DIRETTA::Profile>(pm));
        return;
    }

    // SelfProfile path: direct Sync calls (no target adaptation)
    switch (effectiveMode) {
        case DirettaTransferMode::AUTO_SDK: {
            // Sync::configTransferAuto(minSyncTime, targetCycle, maxCycle):
            // "Minimum Sync System Time / Target Cycle Time (zero = default) /
            // Maximum Cycle Time (recovery when the system is busy)". SinHost
            // uses (200 µs, 0, 100 ms); --cycle-min-time overrides the minimum.
            ACQUA::Clock minSync = (m_config.cycleMinTime > 0)
                ? ACQUA::Clock::MicroSeconds(m_config.cycleMinTime)
                : ACQUA::Clock::MicroSeconds(200);
            // --cycle-time, when given, is the "Target Cycle Time" (zero = SDK default)
            ACQUA::Clock target = m_config.cycleTimeAuto ? ACQUA::Clock::MicroSeconds(0) : cycleTime;
            DIRETTA_LOG("Using SDK Auto (min=" << minSync.getMicroSeconds() << "us, target="
                        << (m_config.cycleTimeAuto ? "default" : std::to_string(target.getMicroSeconds()) + "us")
                        << ", max=100ms)");
            configTransferAuto(minSync, target, ACQUA::Clock::MilliSeconds(100));
            break;
        }
        case DirettaTransferMode::FIX_AUTO:
            DIRETTA_LOG("Using FixAuto");
            configTransferFixAuto(cycleTime);
            break;
        case DirettaTransferMode::VAR_AUTO:
            DIRETTA_LOG("Using VarAuto");
            configTransferVarAuto(cycleTime);
            break;
        case DirettaTransferMode::VAR_PRIO_TIME:
            DIRETTA_LOG("Using VarPrioTime");
            configTransferVarPrioTime(m_config.varPrioTime);
            break;
        case DirettaTransferMode::RANDOM: {
            ACQUA::Clock minCycle = (m_config.cycleMinTime > 0)
                ? ACQUA::Clock::MicroSeconds(m_config.cycleMinTime)
                : ACQUA::Clock::MicroSeconds(333);
            DIRETTA_LOG("Using Random (min=" << m_config.cycleMinTime << "us, max=" << cycleTime.getMicroSeconds() << "us)");
            configTransferRandom(minCycle, cycleTime, 1);
            break;
        }
        case DirettaTransferMode::VAR_MAX:
        default:
            DIRETTA_LOG("Using VarMax");
            configTransferVarMax(cycleTime);
            break;
    }
}

// In a FIX profile the SDK sends exactly getCycleSize() bytes per cycle and
// expects getNewStream() to hand it that much: with our usual 1 ms buffers
// (half a 2 ms cycle) the target stayed silent although the ring was full
// and every callback answered (observed with --transfer-mode auto-sdk on a
// Holo Red: cycle=2000µs cycleSize=704B, ourBytesPerBuffer=352). VARIABLE
// profiles adapt to whatever we give, so nothing changes for them. The
// 44.1 kHz drift accumulator is disabled: a fixed cycle is a fixed byte
// count, the SDK's clock feedback owns the timing.
void DirettaSync::alignBufferToNegotiatedCycle() {
    if (getMode() != DIRETTA::Profile::FIX) return;
    size_t cycleSize = getCycleSize();
    if (cycleSize == 0) return;

    int channels = m_channels.load(std::memory_order_acquire);
    int bytesPerFrame = m_bytesPerFrame.load(std::memory_order_acquire);
    if (bytesPerFrame <= 0) bytesPerFrame = 4 * std::max(1, channels);  // DSD: 32-bit groups
    int frames = static_cast<int>(cycleSize / bytesPerFrame);
    // DoP keeps every pop an even number of frames so a silence -> audio
    // transition always resumes on a 0x05 marker (v2.5.8 invariant).
    if (m_isDoPMode.load(std::memory_order_acquire) && (frames & 1)) frames--;
    int bytesPerBuffer = frames * bytesPerFrame;
    if (bytesPerBuffer <= 0) return;
    if (bytesPerBuffer != static_cast<int>(cycleSize)) {
        LOG_WARN("[DirettaSync] FIX profile: cycleSize " << cycleSize << " B is not a whole number of "
                 << bytesPerFrame << "-byte frames"
                 << (m_isDoPMode.load(std::memory_order_acquire) ? " (DoP even-frame rule)" : "")
                 << " — sending " << bytesPerBuffer << " B per callback");
    }

    int previous = m_bytesPerBuffer.load(std::memory_order_acquire);
    if (bytesPerBuffer == previous && m_framesPerBufferRemainder.load(std::memory_order_acquire) == 0) return;

    m_bytesPerBuffer.store(bytesPerBuffer, std::memory_order_release);
    m_framesPerBufferRemainder.store(0, std::memory_order_release);
    m_framesPerBufferAccumulator.store(0, std::memory_order_release);
    m_consumerStateGen.fetch_add(1, std::memory_order_release);

    LOG_INFO("[DirettaSync] FIX profile: callback buffer " << previous << " -> " << bytesPerBuffer
             << " bytes (cycleSize=" << cycleSize << ", " << bytesPerBuffer / bytesPerFrame << " frames)");
}

// What the SDK actually negotiated. DRUP never read these before, so nobody
// knew whether the "1 ms" callback size, the computed cycle and the packet
// count the SDK settled on matched — every tuning discussion was blind.
void DirettaSync::logNegotiatedProfile(const char* when) {
    static const char* modeNames[] = {"VARIABLE", "FIX", "RANDOM", "TRIANGOLO"};
    int mode = static_cast<int>(getMode());
    const char* modeName = (mode >= 0 && mode < 4) ? modeNames[mode] : "?";
    const auto& info = getSinkInfo();
    LOG_INFO("[DirettaSync] SDK profile " << when
             << ": cycle=" << getCycleTime().getMicroSeconds() << "us"
             << " minCycle=" << getMinCycleTime().getMicroSeconds() << "us"
             << " cycleSize=" << getCycleSize() << "B"
             << " packets/cycle=" << getCyclePackets()
             << " mode=" << modeName
             << " msMode=" << sdkMsMode(*this)
             << " latency=" << getLatency().getMicroSeconds() << "us"
             << " sink{latencyBuffer=" << info.latencyBuffer
             << " latencyMax=" << info.latencyMax
             << " maxSize=" << info.maxSize
             << " reqMTU=" << info.reqMTU
             << " maxMTU=" << info.maxMTU << "}"
             << " ourBytesPerBuffer=" << m_bytesPerBuffer.load(std::memory_order_relaxed));
}

unsigned int DirettaSync::calculateCycleTime(uint32_t sampleRate, int channels, int bitsPerSample) {
    if (!m_config.cycleTimeAuto || !m_calculator) {
        return m_config.cycleTime;
    }
    return m_calculator->calculate(sampleRate, channels, bitsPerSample);
}
