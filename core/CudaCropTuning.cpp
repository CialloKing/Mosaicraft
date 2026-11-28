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

std::uint64_t cudaCropReserveBytes(std::uint64_t total)
{
    return std::max<std::uint64_t>(2ull * 1024 * 1024 * 1024, total / 10);
}

std::uint64_t cudaCropImageBytes(std::uint64_t pixels)
{
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    return pixels > (max - kCudaCropSessionBytes) / 128 ? max : kCudaCropSessionBytes + 128 * pixels;
}

bool cudaCropMemoryFits(CudaCropMemory memory, std::uint64_t reserved, std::uint64_t additional)
{
    const auto safety = cudaCropReserveBytes(memory.total);
    return memory.free >= safety && memory.free - safety >= reserved && memory.free - safety - reserved >= additional;
}

int cudaCropSessionLimit(std::size_t images, int requested, int workers, int smCount, bool concurrent,
                        CudaCropMemory memory)
{
    if (!concurrent || smCount < 1 || images < (requested ? 32u : 128u))
    {
        return 1;
    }
    const auto image = cudaCropImageBytes(kCudaCropConcurrentPixels);
    const auto first = cudaCropReserveBytes(memory.total) + image;
    const auto extra = memory.free > first ? (memory.free - first) / (image + kCudaCropSessionBytes) : 0;
    return std::min({kCudaCropMaxSessions, requested ? requested : images < 1024 ? 2 : kCudaCropMaxSessions,
                     (smCount - 1) / 8 + 1, std::max(1, workers - 2),
                     1 + static_cast<int>(std::min<std::uint64_t>(extra, kCudaCropMaxSessions - 1))});
}

void CudaCropWorkload::add(std::uint64_t paddedPixels, bool isPng)
{
    constexpr std::array<std::uint64_t, 5> bounds{0, 1'000'000, 2'000'000, 4'000'000, 16'000'000};
    ++sizes[static_cast<std::size_t>(std::lower_bound(bounds.begin(), bounds.end(), paddedPixels) - bounds.begin())];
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

CudaCropTuner::CudaCropTuner(std::size_t images, int limit, Hint hint)
    : m_images(images), m_budget(std::min<std::size_t>(2048, images / 4)),
      m_window(images >= 128 ? std::min<std::size_t>(32, images / 16) : 0),
      m_limit(std::clamp(limit, 1, images < 1024 ? 2 : kCudaCropMaxSessions)),
      m_short(images < 1024), m_tuning(images >= 128 && m_limit > 1), m_hint(std::move(hint))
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
           sample.eligible >= images / 2 && sample.peak >= sessions;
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
    if (!m_phase.tuning)
    {
        observe(sample, now);
        return;
    }
    m_positions += m_phase.images;
    if (!m_tuning)
    {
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
        if (!valid(sample, m_window, 1) || (m_profile && !m_profile->comparable(sample.workload)))
        {
            return;
        }
        chooseCandidate();
    }
    ++m_step;
    if (m_step == 4)
    {
        const auto &a = m_pair[0], &b = m_pair[1], &c = m_pair[2], &d = m_pair[3];
        const bool paired = valid(b, m_window, m_candidate) && valid(c, m_window, m_candidate) && valid(d, m_window, 1) &&
                            a.workload.comparable(b.workload) && d.workload.comparable(c.workload);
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

void CudaCropTuner::limitTo(int sessions)
{
    m_limit = std::min(m_limit, std::max(1, sessions));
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
