#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>

namespace mosaicraft::detail
{
inline constexpr int kCudaCropMaxSessions = 8;
inline constexpr std::uint64_t kCudaCropSafetyBytes = 256ull * 1024 * 1024;
inline constexpr std::uint64_t kCudaCropCachedInputPixels = 4'000'000;
inline constexpr std::uint64_t kCudaCropSessionBytes = 512ull * 1024 * 1024;

struct CudaCropMemory
{
    std::uint64_t free = 0;
    std::uint64_t observedDeviceBytes = 0;
};

// Zero means automatic. An empty optional means the spelling was invalid.
std::optional<int> parseCudaCropSessions(std::string_view value);
std::uint64_t cudaCropImageBytes(std::uint64_t pixels, std::uint64_t extraSessionBytes = 0);
bool cudaCropMemoryFits(CudaCropMemory memory, std::uint64_t reserved, std::uint64_t additional);
int cudaCropHardwareSessionLimit(std::size_t images, int requested, int workers, int smCount, bool concurrent);
int cudaCropSessionLimit(std::size_t images, int requested, int workers, int smCount, bool concurrent,
                        CudaCropMemory memory, std::uint64_t extraSessionBytes = 0);

struct CudaCropWorkload
{
    std::array<std::size_t, 6> sizes{};
    double pixels = 0;
    std::size_t png = 0;

    static std::size_t bucket(std::uint64_t paddedPixels);
    void add(std::uint64_t paddedPixels, bool isPng);
    std::size_t count() const;
    bool comparable(const CudaCropWorkload &other) const;
};

struct CudaCropSample
{
    CudaCropWorkload workload;
    std::size_t saved = 0, cudaImages = 0;
    int peak = 0;
    bool interrupted = false;
    bool decoderStarved = false, writerBlocked = false, memoryLimited = false;
    std::uint64_t peakDeviceBytes = 0;
    double seconds = 0;
    std::size_t processed = 0;
    bool mixed = false;
    std::array<std::size_t, 4> inputFormats{}, outputFormats{};
    std::array<std::size_t, kCudaCropMaxSessions> laneImages{};
    std::array<double, kCudaCropMaxSessions + 1> activeSeconds{};
    std::array<double, 6> soloSeconds{};
    std::array<std::size_t, 6> soloImages{};
};

struct CudaCropTuningDiagnostics
{
    std::size_t workload = 0, concurrency = 0, decode = 0, write = 0, memory = 0, output = 0;
};

struct CudaCropPerformance
{
    int sessions = 0;
    std::size_t runs = 0, windows = 0, memoryLimits = 0;
    double throughput = 0, squaredDeviation = 0;
    std::uint64_t peakDeviceBytes = 0;

    bool trusted() const;
    void merge(const CudaCropPerformance &other);
};

class CudaCropTuner
{
public:
    using Clock = std::chrono::steady_clock;
    using Hint = std::function<int(const CudaCropWorkload &)>;
    using ProfileLookup = std::function<std::optional<CudaCropPerformance>(const CudaCropWorkload &)>;
    struct Phase
    {
        std::size_t images;
        int sessions;
        bool warmup = false;
        bool tuning = false;
    };
    struct Result
    {
        CudaCropWorkload workload;
        int sessions;
    };

    CudaCropTuner(std::size_t images, int limit, Hint hint = {}, ProfileLookup profiles = {}, bool online = false);
    bool online() const
    {
        return m_online;
    }
    int desiredSessions() const
    {
        return m_candidate ? m_candidate : m_selected;
    }
    int dispatchTarget() const;
    void admitted();
    void discardOnlineTail(std::size_t images)
    {
        m_completed += images;
    }
    bool onlineWindowComplete(std::size_t images, double seconds) const;
    void completeOnline(const CudaCropSample &sample, Clock::time_point now);
    void pauseOnlineForMemory(Clock::time_point now);
    Phase next();
    void complete(const CudaCropSample &sample, Clock::time_point now);
    void limitTo(int sessions);
    int selected() const
    {
        return m_selected;
    }
    std::size_t positions() const
    {
        return m_positions;
    }
    std::size_t validTrials() const
    {
        return m_trials;
    }
    std::size_t slowdowns() const
    {
        return m_slowdowns;
    }
    bool cacheHit() const
    {
        return m_cacheHit;
    }
    bool profileHit() const
    {
        return m_verifyingHistory;
    }
    bool usesProfiles() const
    {
        return bool(m_profiles);
    }
    const CudaCropTuningDiagnostics &diagnostics() const
    {
        return m_diagnostics;
    }
    std::optional<Result> result() const;
    const auto &performance() const
    {
        return m_performance;
    }
    const auto &profileWorkload() const
    {
        return m_profile;
    }

private:
    void chooseCandidate();
    void chooseBest();
    void restart();
    void observe(const CudaCropSample &sample, Clock::time_point now);
    bool valid(const CudaCropSample &sample, std::size_t images, int sessions) const;
    Phase nextProgressive();
    void completeProgressive(const CudaCropSample &sample);
    void observeProgressive(const CudaCropSample &sample);
    std::optional<double> onlineRatio(const CudaCropSample &reference, const CudaCropSample &sample) const;
    bool onlineEligible(const CudaCropSample &sample, int sessions);
    void rememberOnline(const CudaCropSample &sample, int sessions, double rate);

    std::size_t m_images, m_budget, m_window, m_completed = 0, m_positions = 0;
    std::size_t m_trials = 0, m_slowdowns = 0, m_lastChange = 0;
    int m_limit, m_selected = 1, m_candidate = 0, m_step = 0, m_warm = 0, m_enabled = 1;
    unsigned m_slow = 0, m_changed = 0;
    bool m_short, m_tuning, m_cacheHit = false, m_trialReady = false;
    Phase m_phase{};
    Clock::time_point m_changedAt{};
    std::optional<CudaCropSample> m_reference;
    std::optional<CudaCropWorkload> m_profile;
    std::array<CudaCropSample, 4> m_pair{};
    std::array<bool, kCudaCropMaxSessions + 1> m_attempted{};
    std::array<double, kCudaCropMaxSessions + 1> m_scores{};
    Hint m_hint;
    CudaCropTuningDiagnostics m_diagnostics;
    enum class Stage
    {
        Prefix, Warmup, Sample, Stable
    };
    ProfileLookup m_profiles;
    Stage m_stage = Stage::Prefix;
    bool m_verifyingHistory = false;
    std::array<CudaCropPerformance, kCudaCropMaxSessions + 1> m_performance{};
    std::optional<CudaCropSample> m_anchor;
    CudaCropPerformance m_trial;
    double m_anchorThroughput = 0;

    bool m_online, m_onlineProbed = false, m_onlinePressure = false, m_onlineRecheckLower = false;
    unsigned m_onlineSamples = 0;
    int m_onlineHistory = 0;
    double m_onlineRatio = 0, m_onlineSelectedRate = 1;
    Clock::time_point m_onlineRetryAt{};
    std::optional<CudaCropSample> m_onlineAnchor;
    std::array<double, 6> m_soloSeconds{};
    std::array<std::size_t, 6> m_soloImages{};
};
}
