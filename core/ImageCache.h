#pragma once

#include "UnicodeIO.h"
#include <chrono>
#include <functional>
#include <future>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <opencv2/imgproc.hpp>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mosaicraft
{

class ImageCache
{
    struct Key
    {
        int id, width, height;
        bool operator==(const Key &other) const
        {
            return id == other.id && width == other.width && height == other.height;
        }
    };
    struct Hash
    {
        size_t operator()(const Key &key) const
        {
            size_t hash = std::hash<int>{}(key.id);
            hash ^= std::hash<int>{}(key.width) + (hash << 6) + (hash >> 2);
            return hash ^ (std::hash<int>{}(key.height) + (hash << 6) + (hash >> 2));
        }
    };
    struct Entry
    {
        std::shared_ptr<const cv::Mat> image;
        std::list<Key>::iterator position;
        size_t bytes;
        bool idle;
    };

  public:
    static constexpr size_t kDefaultBudget = 512ULL * 1024 * 1024;
    explicit ImageCache(size_t budget = kDefaultBudget, bool benchmark = false, std::vector<int> *accessTrace = nullptr)
        : m_budget(budget), m_benchmark(benchmark), m_accessTrace(accessTrace)
    {
    }

    using Image = std::shared_ptr<const cv::Mat>;

    Image findShared(int id, int width, int height, bool touch = false)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto entry = m_entries.find(Key{id, width, height});
        if (entry == m_entries.end())
        {
            return {};
        }
        if (touch)
        {
            touchEntry(entry->second);
        }
        return entry->second.image;
    }

    struct Material
    {
        int id, width, height;
    };

    void keepMaterials(const std::vector<Material> &used, const std::vector<Material> &active)
    {
        std::unordered_set<Key, Hash> retained;
        for (const auto &material : used)
        {
            retained.insert({material.id, material.width, material.height});
        }
        std::unordered_set<Key, Hash> preferred;
        for (const auto &material : active)
        {
            preferred.insert({material.id, material.width, material.height});
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_preferred = std::move(preferred);
        for (auto entry = m_entries.begin(); entry != m_entries.end();)
        {
            const auto current = entry++;
            if (!retained.count(current->first))
            {
                erase(current);
            }
        }
        // Move nodes in eviction order so changing documents preserves recency within each group.
        for (auto *list : {&m_idle, &m_lru})
        {
            for (auto node = list->begin(); node != list->end();)
            {
                const auto current = node++;
                auto &entry = m_entries.find(*current)->second;
                const bool idle = !m_preferred.count(*current);
                if (entry.idle != idle)
                {
                    auto &destination = idle ? m_idle : m_lru;
                    destination.splice(destination.end(), *list, current);
                    entry.idle = idle;
                }
            }
        }
        m_prioritize = true;
    }
    struct Stats
    {
        size_t hits = 0, decodes = 0, peakBytes = 0, sharedLoads = 0, evictions = 0;
        std::chrono::nanoseconds lockWait{};
    };

    void setUseCounts(std::unordered_map<int, size_t> counts)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_remaining = std::move(counts);
        m_managed = true;
    }

    void finishUse(int id, int width, int height)
    {
        auto lock = accessLock();
        auto remaining = m_remaining.find(id);
        if (remaining != m_remaining.end() && remaining->second > 0 && --remaining->second == 0)
        {
            auto entry = m_entries.find(Key{id, width, height});
            if (entry != m_entries.end())
            {
                erase(entry);
            }
        }
    }

    Stats stats() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_stats;
    }

    struct LoadTimes
    {
        int64_t decodeNs = 0, resizeNs = 0;
    };
    Image getShared(int imageId, const std::string &path, int width, int height, LoadTimes *times = nullptr)
    {
        return getSharedWithLoader(imageId, width, height,
                                   [&]()
                                   {
                                       using Clock = std::chrono::steady_clock;
                                       const auto start = times ? Clock::now() : Clock::time_point{};
                                       cv::Mat source = imreadUnicode(path, cv::IMREAD_COLOR);
                                       const auto decoded = times ? Clock::now() : Clock::time_point{};
                                       if (times)
                                       {
                                           times->decodeNs = std::chrono::duration_cast<std::chrono::nanoseconds>(decoded - start).count();
                                       }
                                       if (source.empty() || (source.cols == width && source.rows == height))
                                       {
                                           return source;
                                       }
                                       cv::Mat resized;
                                       cv::resize(source, resized, cv::Size(width, height), 0, 0, cv::INTER_AREA);
                                       if (times)
                                       {
                                           times->resizeNs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - decoded).count();
                                       }
                                       return resized;
                                   });
    }

    template <class Loader> Image getSharedWithLoader(int imageId, int width, int height, Loader &&loader,
                                                     bool allowEviction = true, bool retain = true)
    {
        const Key key{imageId, width, height};
        std::shared_future<Image> pending;
        // A promise allocates shared state. Only the worker that decodes a miss needs one.
        std::optional<std::promise<Image>> promise;
        {
            auto lock = accessLock();
            if (m_accessTrace)
            {
                m_accessTrace->push_back(imageId);
            }
            auto found = m_entries.find(key);
            if (found != m_entries.end())
            {
                touchEntry(found->second);
                if (m_benchmark)
                {
                    ++m_stats.hits;
                }
                return found->second.image;
            }
            auto loading = m_loading.find(key);
            if (loading != m_loading.end())
            {
                pending = loading->second;
                if (m_benchmark)
                {
                    ++m_stats.sharedLoads;
                }
            }
            else
            {
                promise.emplace();
                pending = promise->get_future().share();
                m_loading.emplace(key, pending);
                if (m_benchmark)
                {
                    ++m_stats.decodes;
                }
            }
        }
        if (!promise)
        {
            // 等待和解码都在全局锁外，其他图片可以继续加载。
            return pending.get();
        }
        try
        {
            cv::Mat pixels = loader();
            Image image = pixels.empty() ? Image{} : std::make_shared<const cv::Mat>(std::move(pixels));
            {
                auto lock = accessLock();
                const size_t bytes = image ? image->total() * image->elemSize() : 0;
                const auto uses = m_remaining.find(imageId);
                const bool reusable = !m_managed || (uses != m_remaining.end() && uses->second > 1);
                const auto limit = cacheBudget();
                if (image && bytes <= limit && reusable && retain)
                {
                    while (allowEviction && m_bytes > limit - bytes)
                    {
                        evict();
                        if (m_benchmark)
                        {
                            ++m_stats.evictions;
                        }
                    }
                    if (m_bytes <= limit - bytes)
                    {
                        const bool idle = m_prioritize && !m_preferred.count(key);
                        auto &list = idle ? m_idle : m_lru;
                        auto [entry, inserted] = m_entries.emplace(key, Entry{image, list.end(), bytes, idle});
                        if (inserted)
                        {
                            try
                            {
                                list.push_back(key);
                            }
                            catch (...)
                            {
                                m_entries.erase(entry);
                                throw;
                            }
                            entry->second.position = std::prev(list.end());
                            m_bytes += bytes;
                            if (m_benchmark)
                            {
                                m_stats.peakBytes = std::max(m_stats.peakBytes, m_bytes);
                            }
                        }
                    }
                }
                promise->set_value(image);
                m_loading.erase(key);
            }
            return image;
        }
        catch (...)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            // 每条完成路径都兑现 promise，失败不能让其他工作线程永久等待。
            promise->set_exception(std::current_exception());
            m_loading.erase(key);
            throw;
        }
    }

    // 兼容需要修改像素的调用方；复制发生在锁外。
    cv::Mat getOrLoad(int imageId, const std::string &path, int width, int height)
    {
        auto image = getShared(imageId, path, width, height);
        return image ? image->clone() : cv::Mat{};
    }

    void setBudget(size_t bytes)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_budget = bytes;
        trim();
    }

    void clear()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_entries.clear();
        m_lru.clear();
        m_idle.clear();
        m_bytes = 0;
    }

    size_t cachedBytes() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_bytes;
    }

    size_t budget() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_budget;
    }

    class Workspace
    {
    public:
        Workspace(ImageCache &owner, size_t bytes) : owner(owner), bytes(bytes)
        {
        }
        Workspace(const Workspace &) = delete;
        Workspace &operator=(const Workspace &) = delete;
        ~Workspace()
        {
            std::lock_guard<std::mutex> lock(owner.m_mutex);
            owner.m_workspace -= bytes;
        }
    private:
        ImageCache &owner;
        size_t bytes;
    };

    std::unique_ptr<Workspace> tryWorkspace(uint64_t bytes, bool allowEviction, size_t minimum = 0)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto total = std::max(m_budget, minimum);
        const auto limit = total - std::min(total, m_workspace);
        if (bytes > limit || (!allowEviction && bytes > limit - std::min(limit, m_bytes)))
        {
            return {};
        }
        auto lease = std::make_unique<Workspace>(*this, static_cast<size_t>(bytes));
        m_workspace += static_cast<size_t>(bytes);
        trim();
        return lease;
    }

    size_t residentBytes() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_bytes + m_workspace;
    }

    size_t freeWorkspace(size_t minimum = 0) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto total = std::max(m_budget, minimum);
        return total - std::min(total, m_workspace);
    }

  private:
    mutable std::mutex m_mutex;
    std::unordered_map<Key, Entry, Hash> m_entries;
    std::list<Key> m_lru, m_idle;
    size_t m_budget;
    size_t m_bytes = 0;
    size_t m_workspace = 0;
    bool m_benchmark = false, m_managed = false;
    std::vector<int> *m_accessTrace;
    Stats m_stats;
    std::unordered_map<int, size_t> m_remaining;
    std::unordered_map<Key, std::shared_future<Image>, Hash> m_loading;
    std::unordered_set<Key, Hash> m_preferred;
    bool m_prioritize = false;

    size_t cacheBudget() const
    {
        return m_budget - std::min(m_budget, m_workspace);
    }

    void trim()
    {
        while (m_bytes > cacheBudget())
        {
            evict();
        }
    }

    void touchEntry(const Entry &entry)
    {
        auto &list = entry.idle ? m_idle : m_lru;
        list.splice(list.end(), list, entry.position);
    }

    void evict()
    {
        // A background project's old pixels go first. Within each group use recency.
        erase(m_entries.find((m_idle.empty() ? m_lru : m_idle).front()));
    }

    std::unique_lock<std::mutex> accessLock()
    {
        using Clock = std::chrono::steady_clock;
        const auto start = m_benchmark ? Clock::now() : Clock::time_point{};
        std::unique_lock<std::mutex> lock(m_mutex);
        if (m_benchmark)
        {
            m_stats.lockWait += Clock::now() - start;
        }
        return lock;
    }

    void erase(std::unordered_map<Key, Entry, Hash>::iterator entry)
    {
        m_bytes -= entry->second.bytes;
        (entry->second.idle ? m_idle : m_lru).erase(entry->second.position);
        m_entries.erase(entry);
    }
};

} // namespace mosaicraft
