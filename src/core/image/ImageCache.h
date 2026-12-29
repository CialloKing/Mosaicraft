#pragma once

#include "core/runtime/platform/UnicodeIO.h"
#include <chrono>
#include <functional>
#include <future>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <opencv2/imgproc.hpp>
#include <unordered_map>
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
    };

  public:
    static constexpr size_t kDefaultBudget = 512ULL * 1024 * 1024;
    explicit ImageCache(size_t budget = kDefaultBudget, bool benchmark = false, std::vector<int> *accessTrace = nullptr)
        : m_budget(budget), m_benchmark(benchmark), m_accessTrace(accessTrace)
    {
    }

    using Image = std::shared_ptr<const cv::Mat>;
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

    static cv::Mat resizeTile(cv::Mat source, cv::Size size)
    {
        if (source.empty() || source.size() == size)
        {
            return source;
        }
        cv::Mat resized;
        cv::resize(source, resized, size, 0, 0, cv::INTER_AREA);
        return resized;
    }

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
                                       auto resized = resizeTile(std::move(source), {width, height});
                                       if (times)
                                       {
                                           times->resizeNs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - decoded).count();
                                       }
                                       return resized;
                                   });
    }

    template <class Loader> Image getSharedWithLoader(int imageId, int width, int height, Loader &&loader,
                                                      bool evict = true)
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
                m_lru.splice(m_lru.end(), m_lru, found->second.position);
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
                if (image && bytes <= m_budget && reusable && (evict || bytes <= m_budget - m_bytes))
                {
                    while (m_bytes > m_budget - bytes && !m_lru.empty())
                    {
                        erase(m_entries.find(m_lru.front()));
                        if (m_benchmark)
                        {
                            ++m_stats.evictions;
                        }
                    }
                    insert(key, image, bytes);
                    if (m_benchmark)
                    {
                        m_stats.peakBytes = std::max(m_stats.peakBytes, m_bytes);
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

    Image find(int id, int width, int height) const
    {
        const std::lock_guard lock(m_mutex);
        const auto found = m_entries.find(Key{id, width, height});
        return found == m_entries.end() ? Image{} : found->second.image;
    }

    void remove(int id, int width, int height)
    {
        const std::lock_guard lock(m_mutex);
        const auto found = m_entries.find(Key{id, width, height});
        if (found != m_entries.end())
        {
            erase(found);
        }
    }

    void setBudget(size_t bytes)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_budget = bytes;
        while (m_bytes > m_budget)
        {
            erase(m_entries.find(m_lru.front()));
            if (m_benchmark)
            {
                ++m_stats.evictions;
            }
        }
    }

    // 已解码的像素可填充剩余额度，不能挤掉正在使用的缓存。
    void insertIfSpace(int id, const cv::Mat &pixels, bool original = false)
    {
        if (pixels.empty())
        {
            return;
        }
        const Key key{id, original ? 0 : pixels.cols, original ? 0 : pixels.rows};
        const auto bytes = pixels.total() * pixels.elemSize();
        const std::lock_guard lock(m_mutex);
        if (bytes <= m_budget - m_bytes && !m_entries.count(key))
        {
            insert(key, std::make_shared<const cv::Mat>(pixels), bytes);
            if (m_benchmark)
            {
                m_stats.peakBytes = std::max(m_stats.peakBytes, m_bytes);
            }
        }
    }

    std::vector<std::pair<int, Image>> takeImages()
    {
        const std::lock_guard lock(m_mutex);
        std::vector<std::pair<int, Image>> images;
        images.reserve(m_entries.size());
        for (const auto &key : m_lru)
        {
            images.emplace_back(key.id, std::move(m_entries.find(key)->second.image));
        }
        m_entries.clear();
        m_lru.clear();
        m_bytes = 0;
        return images;
    }

    void clear()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_entries.clear();
        m_lru.clear();
        m_bytes = 0;
    }

    size_t cachedBytes() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_bytes;
    }

    size_t spareBytes() const
    {
        const std::lock_guard lock(m_mutex);
        return m_budget - m_bytes;
    }

  private:
    mutable std::mutex m_mutex;
    std::unordered_map<Key, Entry, Hash> m_entries;
    std::list<Key> m_lru;
    size_t m_budget;
    size_t m_bytes = 0;
    bool m_benchmark = false, m_managed = false;
    std::vector<int> *m_accessTrace;
    Stats m_stats;
    std::unordered_map<int, size_t> m_remaining;
    std::unordered_map<Key, std::shared_future<Image>, Hash> m_loading;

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

    void insert(const Key &key, const Image &image, size_t bytes)
    {
        m_lru.push_back(key);
        try
        {
            m_entries.emplace(key, Entry{image, std::prev(m_lru.end()), bytes});
        }
        catch (...)
        {
            m_lru.pop_back();
            throw;
        }
        m_bytes += bytes;
    }

    void erase(std::unordered_map<Key, Entry, Hash>::iterator entry)
    {
        m_bytes -= entry->second.bytes;
        m_lru.erase(entry->second.position);
        m_entries.erase(entry);
    }
};

} // namespace mosaicraft
