#include "CudaCropTuning.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <numeric>
#include <utility>

namespace mosaicraft::detail
{
std::optional<int> parseCudaCropSessions(std::string_view value)
{
    if (value.empty())
    {
        return std::nullopt;
    }
    if (value == "auto")
    {
        return 0;
    }
    int sessions = 0;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), sessions);
    if (result.ec == std::errc{} && result.ptr == value.data() + value.size() && sessions >= 1 && sessions <= kCudaCropMaxSessions)
    {
        return sessions;
    }
    return std::nullopt;
}

std::uint64_t cudaCropImageBytes(std::uint64_t pixels, std::uint64_t extraSessionBytes)
{
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    const auto session = kCudaCropSessionBytes + extraSessionBytes;
    return pixels > (max - session) / 128 ? max : session + 128 * pixels;
}

bool cudaCropMemoryFits(CudaCropMemory memory, std::uint64_t reserved, std::uint64_t additional)
{
    return memory.free >= kCudaCropSafetyBytes && memory.free - kCudaCropSafetyBytes >= reserved &&
           memory.free - kCudaCropSafetyBytes - reserved >= additional;
}

int cudaCropHardwareSessionLimit(std::size_t images, int requested, int workers, int smCount, bool concurrent)
{
    if (!concurrent || smCount < 1 || images < (requested ? 32u : 128u))
    {
        return 1;
    }
    return std::min({kCudaCropMaxSessions, requested ? requested : images < 1024 ? 2 : kCudaCropMaxSessions,
                     (smCount - 1) / 8 + 1, std::max(1, workers - 2)});
}

int cudaCropSessionLimit(std::size_t images, int requested, int workers, int smCount, bool concurrent,
                        CudaCropMemory memory, std::uint64_t extraSessionBytes)
{
    // Estimate the startup search range before decoding. Dispatch checks each actual image.
    const auto image = cudaCropImageBytes(4'000'000, extraSessionBytes);
    const auto first = kCudaCropSafetyBytes + image;
    const auto extra = memory.free > first ? (memory.free - first) / (image + kCudaCropSessionBytes) : 0;
    return std::min(cudaCropHardwareSessionLimit(images, requested, workers, smCount, concurrent),
                    1 + static_cast<int>(std::min<std::uint64_t>(extra, kCudaCropMaxSessions - 1)));
}

std::size_t CudaCropWorkload::bucket(std::uint64_t paddedPixels)
{
    constexpr std::array<std::uint64_t, 5> bounds{0, 1'000'000, 2'000'000, 4'000'000, 16'000'000};
    return static_cast<std::size_t>(std::lower_bound(bounds.begin(), bounds.end(), paddedPixels) - bounds.begin());
}

void CudaCropWorkload::add(std::uint64_t paddedPixels, bool isPng)
{
    ++sizes[bucket(paddedPixels)];
    pixels += static_cast<double>(paddedPixels);
    png += isPng;
}

std::size_t CudaCropWorkload::count() const
{
    return std::accumulate(sizes.begin(), sizes.end(), std::size_t{});
}

bool CudaCropWorkload::comparable(const CudaCropWorkload &other) const
{
    const double a = static_cast<double>(count()), b = static_cast<double>(other.count());
    if (a == 0 || b == 0 || std::abs(png / a - other.png / b) > 0.15)
    {
        return false;
    }
    double distance = 0;
    for (std::size_t i = 0; i < sizes.size(); ++i)
    {
        distance += std::abs(sizes[i] / a - other.sizes[i] / b);
    }
    const double x = pixels / a, y = other.pixels / b;
    return distance <= 0.30 && std::abs(x - y) <= 0.20 * std::max(x, y);
}

bool CudaCropPerformance::trusted() const
{
    return sessions > 0 && runs >= 2 && windows >= (sessions == 1 ? 2 : 4) && throughput > 0 &&
           std::sqrt(squaredDeviation / (windows - 1)) <= 0.15 * throughput;
}

void CudaCropPerformance::merge(const CudaCropPerformance &other)
{
    if (other.windows == 0 && other.memoryLimits == 0)
    {
        return;
    }
    if (windows == 0 || other.windows == 0)
    {
        // 限流使旧吞吐失效。档位重新积累有效窗口后仍可恢复信任。
        const auto limits = memoryLimits + other.memoryLimits;
        const auto peak = std::max(peakDeviceBytes, other.peakDeviceBytes);
        *this = other;
        memoryLimits = limits;
        peakDeviceBytes = peak;
        return;
    }
    const double delta = other.throughput - throughput;
    const auto combined = windows + other.windows;
    squaredDeviation += other.squaredDeviation + delta * delta * double(windows) * other.windows / combined;
    throughput += delta * other.windows / combined;
    windows = combined;
    runs += other.runs;
    memoryLimits += other.memoryLimits;
    peakDeviceBytes = std::max(peakDeviceBytes, other.peakDeviceBytes);
}

CudaCropTuner::CudaCropTuner(std::size_t images, int limit, Hint hint, ProfileLookup profiles, bool online)
    : m_images(images), m_budget(std::min<std::size_t>(2048, images / 4)),
      m_window(images >= 128 ? std::min<std::size_t>(32, images / 16) : 0),
      m_limit(std::clamp(limit, 1, images < 1024 ? 2 : kCudaCropMaxSessions)),
      m_short(images < 1024), m_tuning(images >= 128 && m_limit > 1), m_hint(std::move(hint)),
      m_profiles(std::move(profiles)), m_online(online)
{
    restart();
}

void CudaCropTuner::restart()
{
    m_tuning = m_tuning && m_limit > 1;
    m_step = 0;
    m_candidate = 0;
    m_warm = m_short ? 0 : 8;
    m_attempted.fill(false);
    m_scores.fill(0);
    m_scores[1] = 1;
    m_trialReady = false;
    m_profile.reset();
}

CudaCropTuner::Phase CudaCropTuner::next()
{
    if (m_profiles)
    {
        return nextProgressive();
    }
    const auto remaining = m_images - m_completed;
    const auto budget = m_budget - m_positions;
    const auto minimum = static_cast<std::size_t>(4 - m_step) * m_window + m_warm +
                         (m_short ? 0 : (m_step == 0 ? 16 : m_step < 3 ? 8 : 0));
    if (m_tuning && minimum <= std::min(remaining, budget))
    {
        const auto sessions = m_step == 1 || m_step == 2 ? m_candidate : 1;
        m_enabled = sessions;
        m_phase = {m_warm ? static_cast<std::size_t>(m_warm) : m_window, sessions, m_warm != 0, true};
    }
    else
    {
        m_tuning = false;
        m_phase = {std::min<std::size_t>(remaining, 128), m_selected, false, false};
    }
    return m_phase;
}

bool CudaCropTuner::valid(const CudaCropSample &sample, std::size_t images, int sessions) const
{
    return !sample.interrupted && sample.saved == images && sample.seconds > 0 &&
           sample.cudaImages >= images / 2 && sample.peak >= sessions;
}

void CudaCropTuner::chooseCandidate()
{
    int hint = 0;
    if (m_hint)
    {
        hint = m_hint(m_pair[0].workload);
        m_hint = {};
    }
    if (hint > 1 && hint <= m_limit && !m_attempted[hint])
    {
        m_candidate = hint;
        m_cacheHit = true;
        return;
    }
    for (int i = 2; i <= m_limit; ++i)
    {
        if (!m_attempted[i])
        {
            m_candidate = i;
            return;
        }
    }
    m_tuning = false;
}

void CudaCropTuner::chooseBest()
{
    const auto top = *std::max_element(m_scores.begin(), m_scores.begin() + m_limit + 1);
    m_selected = 1;
    while (m_scores[m_selected] < 0.97 * top)
    {
        ++m_selected;
    }
}

void CudaCropTuner::complete(const CudaCropSample &sample, Clock::time_point now)
{
    m_completed += m_phase.images;
    if (m_profiles && m_profile && sample.memoryLimited && sample.peak < m_phase.sessions)
    {
        auto &performance = m_performance[m_phase.sessions];
        performance.merge({m_phase.sessions, 0, 0, 1, 0, 0, sample.peakDeviceBytes});
    }
    if (!m_phase.tuning)
    {
        if (m_profiles)
        {
            observeProgressive(sample);
            return;
        }
        observe(sample, now);
        return;
    }
    m_positions += m_phase.images;
    if (!m_tuning)
    {
        return;
    }
    m_diagnostics.decode += sample.decoderStarved;
    m_diagnostics.write += sample.writerBlocked;
    m_diagnostics.memory += sample.memoryLimited;
    if (!m_phase.warmup)
    {
        m_diagnostics.concurrency += sample.peak < m_phase.sessions;
        m_diagnostics.output += sample.saved != m_phase.images || sample.cudaImages < m_phase.images / 2;
    }
    if (m_profiles)
    {
        completeProgressive(sample);
        return;
    }
    if (m_phase.warmup)
    {
        m_warm -= static_cast<int>(std::min<std::size_t>(sample.cudaImages, m_warm));
        if (sample.interrupted)
        {
            m_tuning = false;
        }
        return;
    }
    m_pair[m_step] = sample;
    if (m_step == 0)
    {
        const bool comparable = !m_profile || m_profile->comparable(sample.workload);
        m_diagnostics.workload += !comparable;
        if (!valid(sample, m_window, 1) || !comparable)
        {
            return;
        }
        chooseCandidate();
    }
    ++m_step;
    if (m_step == 4)
    {
        const auto &a = m_pair[0], &b = m_pair[1], &c = m_pair[2], &d = m_pair[3];
        const bool firstComparable = a.workload.comparable(b.workload), lastComparable = d.workload.comparable(c.workload);
        m_diagnostics.workload += !firstComparable + !lastComparable;
        const bool paired = valid(b, m_window, m_candidate) && valid(c, m_window, m_candidate) && valid(d, m_window, 1) &&
                            firstComparable && lastComparable;
        if (paired)
        {
            const double first = a.seconds / b.seconds, last = d.seconds / c.seconds;
            const double score = (first + last) / 2;
            m_scores[m_candidate] = m_short && (first <= 1 || last <= 1 || score < 1.05) ? 0 : score;
            m_profile = a.workload;
            m_trialReady = true;
            ++m_trials;
            chooseBest();
            m_slow = m_changed = 0;
            m_reference.reset();
            m_lastChange = m_completed;
            m_changedAt = now;
        }
        m_attempted[m_candidate] = true;
        m_tuning = std::count(m_attempted.begin() + 2, m_attempted.begin() + m_limit + 1, true) < m_limit - 1;
        m_step = 0;
        return;
    }
    const int nextSessions = m_step == 1 || m_step == 2 ? m_candidate : 1;
    m_warm = !m_short && m_enabled != nextSessions ? 8 : 0;
}

CudaCropTuner::Phase CudaCropTuner::nextProgressive()
{
    constexpr std::size_t window = 8;
    const auto remaining = m_images - m_completed;
    const auto required = m_stage == Stage::Warmup ? 3 * window : window;
    if (!m_tuning || m_stage == Stage::Stable || std::min(remaining, m_budget - m_positions) < required)
    {
        m_stage = Stage::Stable;
        m_phase = {std::min<std::size_t>(remaining, 128), m_selected, false, false};
    }
    else
    {
        m_phase = {window, m_stage == Stage::Prefix ? 1 : m_candidate, m_stage == Stage::Warmup, true};
    }
    return m_phase;
}

void CudaCropTuner::completeProgressive(const CudaCropSample &sample)
{
    if (m_stage == Stage::Warmup)
    {
        // A temporary memory wait belongs in the throughput measurement if this tier could still run.
        m_stage = sample.memoryLimited && sample.peak < m_phase.sessions ? Stage::Stable : Stage::Sample;
        if (m_stage == Stage::Stable && m_verifyingHistory)
        {
            m_selected = 1;
        }
        return;
    }
    const bool usable = valid(sample, m_phase.images, m_phase.sessions) && !sample.writerBlocked;
    if (m_stage == Stage::Prefix)
    {
        if (!usable)
        {
            return;
        }
        m_profile = sample.workload;
        m_anchor = sample;
        m_anchorThroughput = sample.saved / sample.seconds;
        if (const auto profile = m_profiles(sample.workload); profile && profile->sessions <= m_limit && profile->trusted())
        {
            m_candidate = m_selected = profile->sessions;
            m_anchorThroughput = profile->throughput;
            m_verifyingHistory = m_cacheHit = true;
        }
        else
        {
            m_candidate = 2;
            m_cacheHit = m_hint && m_hint(sample.workload) == m_candidate;
        }
        m_stage = m_candidate > 1 ? Stage::Warmup : Stage::Sample;
        return;
    }

    const bool comparable = m_anchor->workload.comparable(sample.workload);
    m_diagnostics.workload += !comparable;
    if (!usable || !comparable)
    {
        m_trial = {};
        if (sample.memoryLimited)
        {
            m_selected = std::min(m_selected, std::max(1, m_candidate - 1));
            m_stage = Stage::Stable;
        }
        return;
    }
    m_trial.merge({m_candidate, 0, 1, 0, sample.saved / sample.seconds, 0, sample.peakDeviceBytes});
    // 整机变慢也会低于历史速度，只有这一轮的单会话对照也支持降档时才撤回。
    const bool slowerProfile = m_verifyingHistory && m_candidate > 1 &&
        m_trial.throughput < 0.95 * m_anchorThroughput && m_trial.throughput < 1.05 * m_anchor->saved / m_anchor->seconds;
    if (m_trial.windows < 2 && (!m_verifyingHistory || slowerProfile))
    {
        return;
    }
    ++m_trials;
    m_trialReady = true;
    if (!m_verifyingHistory && m_performance[1].windows == 0)
    {
        m_performance[1] = {1, 1, 1, 0, m_anchorThroughput, 0, m_anchor->peakDeviceBytes};
    }
    m_trial.runs = 1;
    m_performance[m_candidate] = m_trial;
    if (m_verifyingHistory)
    {
        if (slowerProfile)
        {
            m_selected = std::max(1, m_candidate - 1);
            ++m_slowdowns;
        }
        m_anchorThroughput = m_trial.throughput;
        m_stage = Stage::Stable;
        return;
    }
    if (m_trial.throughput >= 1.05 * m_anchorThroughput)
    {
        m_selected = m_candidate;
        m_anchor = sample;
        m_anchorThroughput = m_trial.throughput;
        ++m_candidate;
        m_trial = {};
        if (m_candidate <= m_limit)
        {
            m_stage = Stage::Warmup;
            return;
        }
    }
    m_stage = Stage::Stable;
}

void CudaCropTuner::observeProgressive(const CudaCropSample &sample)
{
    if (!m_anchor || m_selected < 2 || m_phase.images < 8 ||
        !m_anchor->workload.comparable(sample.workload) || !valid(sample, m_phase.images, m_selected))
    {
        m_slow = 0;
        return;
    }
    m_slow = sample.saved / sample.seconds < 0.95 * m_anchorThroughput ? m_slow + 1 : 0;
    if (m_slow == 2)
    {
        --m_selected;
        ++m_slowdowns;
        m_trialReady = false;
        m_anchor.reset();
        m_slow = 0;
    }
}

void CudaCropTuner::observe(const CudaCropSample &sample, Clock::time_point now)
{
    if (!valid(sample, m_phase.images, m_selected) || m_phase.images < 32)
    {
        return;
    }
    if (!m_reference)
    {
        m_reference = sample;
        return;
    }
    if (m_reference->workload.comparable(sample.workload))
    {
        m_changed = 0;
        const auto expected = static_cast<double>(m_reference->saved) / m_reference->seconds;
        m_slow = static_cast<double>(sample.saved) / sample.seconds <= 0.90 * expected ? m_slow + 1 : 0;
        if (m_slow >= 2 && m_selected > 1)
        {
            --m_selected;
            ++m_slowdowns;
            m_trialReady = false;
            m_slow = 0;
            m_lastChange = m_completed;
            m_changedAt = now;
            m_reference.reset();
        }
        return;
    }
    m_slow = 0;
    if (++m_changed >= 2 && !m_short && m_limit > 1 && m_completed - m_lastChange >= 128 &&
        now - m_changedAt >= std::chrono::seconds(5) && m_budget - m_positions >= 4 * m_window + 24 &&
        m_images - m_completed >= 4 * m_window + 24)
    {
        m_tuning = true;
        restart();
        m_reference.reset();
        m_changed = 0;
    }
}

int CudaCropTuner::dispatchTarget() const
{
    return m_candidate && m_positions < m_budget ? m_candidate : m_selected;
}

void CudaCropTuner::admitted()
{
    if (m_candidate && m_positions < m_budget)
    {
        ++m_positions;
    }
}

bool CudaCropTuner::onlineWindowComplete(std::size_t images, double seconds) const
{
    const auto minimum = m_short && (m_images < 256 || (m_candidate && m_candidate < m_selected)) ? 8u : 16u;
    // Keep room for two clean windows per adjacent tier, plus the in-flight tail at each window boundary.
    const auto ceiling = m_candidate && !m_short && m_limit > 1 ?
        std::clamp<std::size_t>(m_budget / (2 * (m_limit - 1)) - 16, 16, 64) : 64;
    return images >= minimum && (m_short || seconds >= 5 || images >= ceiling);
}

std::optional<double> CudaCropTuner::onlineRatio(const CudaCropSample &reference, const CudaCropSample &sample) const
{
    const auto formatDistance = [](const auto &a, const auto &b, double n, double m)
    {
        double distance = 0;
        for (std::size_t i = 0; i < a.size(); ++i)
        {
            distance += std::abs(a[i] / n - b[i] / m);
        }
        return distance;
    };
    if (!reference.saved || !sample.saved ||
        formatDistance(reference.inputFormats, sample.inputFormats, reference.saved, sample.saved) > 0.40 ||
        formatDistance(reference.outputFormats, sample.outputFormats, reference.saved, sample.saved) > 0.40)
    {
        return std::nullopt;
    }
    const auto totalImages = std::accumulate(m_soloImages.begin(), m_soloImages.end(), std::size_t{});
    const double typical = totalImages ? std::accumulate(m_soloSeconds.begin(), m_soloSeconds.end(), 0.0) / totalImages : 0;
    if (typical > 0)
    {
        const auto work = [&](const CudaCropSample &window)
        {
            double cost = 0;
            std::size_t unmeasured = 0;
            for (std::size_t i = 0; i < window.workload.sizes.size(); ++i)
            {
                const auto images = window.workload.sizes[i];
                const double weight = i == 0 ? 0.25 : m_soloImages[i] >= 2 ?
                    std::clamp(m_soloSeconds[i] / (m_soloImages[i] * typical), 0.25, 4.0) : 1.0;
                unmeasured += i != 0 && m_soloImages[i] < 2 ? images : 0;
                cost += images * weight;
            }
            // Use the same weights on both windows and require coverage on both sides.
            return unmeasured * 5 <= window.saved ? cost / window.seconds : 0.0;
        };
        const double a = work(reference), b = work(sample);
        if (a > 0 && b > 0)
        {
            return b / a;
        }
    }
    if (reference.workload.comparable(sample.workload))
    {
        return (sample.saved / sample.seconds) / (reference.saved / reference.seconds);
    }
    return std::nullopt;
}

bool CudaCropTuner::onlineEligible(const CudaCropSample &sample, int sessions)
{
    const double busy = std::accumulate(sample.activeSeconds.begin() + 1, sample.activeSeconds.end(), 0.0);
    const auto concurrentSeconds = std::accumulate(sample.activeSeconds.begin() + sessions, sample.activeSeconds.end(), 0.0);
    const bool concurrency = sessions == 1 || (busy > 0 && concurrentSeconds >= 0.20 * busy &&
        std::all_of(sample.laneImages.begin(), sample.laneImages.begin() + sessions, [](std::size_t images)
        {
            return images >= 2;
        }));
    const bool output = sample.processed == sample.saved && sample.cudaImages && sample.cudaImages >= sample.saved / 2;
    m_diagnostics.concurrency += !concurrency;
    m_diagnostics.decode += sample.decoderStarved;
    m_diagnostics.write += sample.writerBlocked;
    m_diagnostics.memory += sample.memoryLimited;
    m_diagnostics.output += !output;
    return output && concurrency && sample.seconds > 0 && !sample.interrupted && !sample.decoderStarved && !sample.writerBlocked;
}

void CudaCropTuner::rememberOnline(const CudaCropSample &sample, int sessions, double rate)
{
    if (!m_profile)
    {
        m_profile = sample.workload;
    }
    if (m_profile->comparable(sample.workload))
    {
        auto &entry = m_performance[sessions];
        entry.merge({sessions, 0, 1, 0, rate, 0, sample.peakDeviceBytes});
        entry.runs = 1;
    }
}

void CudaCropTuner::completeOnline(const CudaCropSample &sample, Clock::time_point now)
{
    m_completed += sample.processed;
    const int tier = m_candidate ? m_candidate : m_selected;
    if (sample.memoryLimited)
    {
        auto &entry = m_performance[tier];
        entry.sessions = tier;
        ++entry.memoryLimits;
    }
    if (sample.mixed && (!m_candidate || m_positions < m_budget))
    {
        return; // Tail work is real wall time, but it is not evidence for either tier.
    }
    const bool eligible = !sample.mixed && onlineEligible(sample, tier);
    if (m_candidate)
    {
        const auto ratio = eligible && m_onlineAnchor ? onlineRatio(*m_onlineAnchor, sample) : std::nullopt;
        m_diagnostics.workload += eligible && !ratio;
        if (ratio)
        {
            m_onlineRatio += *ratio;
            rememberOnline(sample, tier, *ratio * m_onlineSelectedRate);
        }
        if (ratio && ++m_onlineSamples < 2 && m_positions < m_budget)
        {
            return;
        }
        if (m_onlineSamples == 2)
        {
            const double average = m_onlineRatio / m_onlineSamples;
            const bool lower = tier < m_selected;
            ++m_trials;
            m_onlineProbed = true;
            if (average >= (lower ? 0.97 : 1.05))
            {
                m_selected = tier;
                m_onlineSelectedRate *= average;
                m_onlineAnchor = sample;
                m_slowdowns += lower;
                m_onlineProbed = lower;
            }
        }
        // A previously successful higher tier can be probed as soon as the adjacent tier is verified again.
        m_onlineRetryAt = !m_onlineProbed && m_onlineHistory > m_selected && m_onlineSamples == 2 ?
            now : now + std::chrono::seconds(5);
        m_candidate = 0;
        m_onlineSamples = 0;
        m_onlineRatio = 0;
        m_slow = 0;
        return;
    }
    if (!eligible)
    {
        return;
    }
    if (m_selected == 1)
    {
        for (std::size_t i = 1; i < m_soloImages.size(); ++i)
        {
            m_soloImages[i] += sample.soloImages[i];
            m_soloSeconds[i] += sample.soloSeconds[i];
        }
    }
    const auto ratio = m_onlineAnchor ? onlineRatio(*m_onlineAnchor, sample) : std::nullopt;
    const bool shifted = m_onlineAnchor && (!ratio || !m_onlineAnchor->workload.comparable(sample.workload));
    m_changed = shifted ? m_changed + 1 : 0;
    if (!m_onlineAnchor || m_changed >= 2)
    {
        m_onlineRecheckLower |= m_selected > 1 && m_changed >= 2;
        m_onlineAnchor = sample;
        m_onlineProbed = false;
        m_slow = m_changed = 0;
    }
    else if (!ratio)
    {
        m_slow = 0;
        return;
    }
    else
    {
        m_slow = *ratio <= 0.92 ? m_slow + 1 : 0;
        if (m_slow >= 2)
        {
            // Compare the lower tier against a recent window, even if both are slower than history.
            m_onlineAnchor = sample;
            m_onlineRecheckLower |= m_selected > 1;
        }
    }
    rememberOnline(sample, m_selected, m_onlineSelectedRate * ratio.value_or(1.0));
    if (m_profiles && m_positions == 0 && !m_cacheHit && m_profile)
    {
        if (const auto history = m_profiles(*m_profile); history && history->trusted())
        {
            m_onlineHistory = history->sessions;
            m_cacheHit = m_verifyingHistory = true;
            if (m_onlineHistory == 1)
            {
                m_onlineRetryAt = now + std::chrono::seconds(5);
            }
        }
        m_profiles = {}; // The cache is a startup hint; subsequent decisions use this batch.
    }
    if (m_onlinePressure && !sample.memoryLimited)
    {
        m_onlineProbed = false;
    }
    m_onlinePressure = sample.memoryLimited;
    const auto window = m_short && (m_images < 256 || m_onlineRecheckLower) ? 8u : 16u;
    if (now < m_onlineRetryAt || m_budget - m_positions < 2 * window || m_images - m_completed < 3 * window)
    {
        return;
    }
    if (m_onlineRecheckLower)
    {
        m_candidate = m_selected - 1;
        m_onlineRecheckLower = false;
    }
    else if (!m_onlineProbed && m_selected < m_limit)
    {
        m_candidate = m_selected + 1;
    }
}

void CudaCropTuner::pauseOnlineForMemory(Clock::time_point now)
{
    m_candidate = 0;
    m_selected = 1;
    m_onlineAnchor.reset();
    m_onlineSamples = 0;
    m_onlineRatio = 0;
    m_onlineSelectedRate = 1;
    m_onlineProbed = m_onlineRecheckLower = false;
    m_slow = m_changed = 0;
    m_onlineRetryAt = now + std::chrono::seconds(5);
}

void CudaCropTuner::limitTo(int sessions)
{
    m_limit = std::min(m_limit, std::max(1, sessions));
    if (m_online)
    {
        pauseOnlineForMemory(Clock::now());
    }
    m_selected = std::min(m_selected, m_limit);
    m_tuning = false;
    m_trialReady = false;
    m_reference.reset();
}

std::optional<CudaCropTuner::Result> CudaCropTuner::result() const
{
    if (m_trialReady)
    {
        return Result{*m_profile, m_selected};
    }
    return std::nullopt;
}
}
