#pragma once

#include "core/features/FeaturePayload.h"

#include <cstdint>
#include <array>
#include <functional>
#include <memory>
#include <limits>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

// 前向声明，避免暴露 sqlite3.h 到头文件
struct sqlite3;
struct sqlite3_stmt;

namespace mosaicraft
{

class LibraryAccess;
class LibraryPaths;
class RuntimeContext;

// ImageRecord — 图片在数据库中的一条完整记录。
// 按特征分层设计：元数据 → 全局颜色 → 区域结构 → 纹理 → 语义。
struct ImageRecord
{
    // ——— 元数据 ———
    int id = 0;
    std::string filePath;           // 归一化图路径
    std::string fileHash;           // 文件内容 hash（去重用）
    std::string format;             // 原格式：jpg / png / webp / bmp
    int srcWidth = 0;               // 原始宽度
    int srcHeight = 0;              // 原始高度
    double aspectRatio = 0.0;       // 宽高比（srcWidth / srcHeight）
    int64_t fileSize = 0;           // 归一化后文件大小（字节）

    // ——— 全局颜色特征 ———
    double avgL = 0.0;              // 平均 LAB-L（亮度）
    double avgA = 0.0;              // 平均 LAB-A
    double avgB = 0.0;              // 平均 LAB-B

    // ——— 亮度统计 ———
    double meanBrightness = 0.0;    // 感知亮度均值
    double stdBrightness = 0.0;     // 感知亮度标准差
    double contrast = 0.0;          // RMS 对比度

    // ——— 颜色统计 ———
    double saturation = 0.0;        // 平均饱和度
    double colorVariance = 0.0;     // 颜色方差

    // ——— 区域结构特征 ———
    // 8×8 LAB Grid：64 格 × 3 通道 = 192 个 float（768 字节 BLOB）
    // 为空表示尚未计算
    std::vector<float> gridLab;

    // ——— 边缘特征 ———
    double edgeDensity = 0.0;       // 边缘像素占比（0~1）

    // ——— 使用统计 ———
    int useCount = 0;               // 被匹配选用的次数

    // ——— 版本标记 ———
    int featureVersion = 0;         // 特征版本，必须与图库元数据及当前程序一致
};

struct ImageColorOrder
{
    std::string fileHash;
    int version = 0;
    std::int64_t key = 0;
    // 同一内容的特征刷新也可能改变平均色；旧缓存缺少来源均值时自动失效。
    double sourceL = std::numeric_limits<double>::quiet_NaN();
    double sourceA = std::numeric_limits<double>::quiet_NaN();
    double sourceB = std::numeric_limits<double>::quiet_NaN();
};

// Database — SQLite 索引的 RAII 封装。
// 素材文件独立存放，全部特征由 SQLite 管理。
class Database
{
public:
    using RecordReadProgress = std::function<void(std::size_t completed)>;
    using MatchingReadProgress = std::function<void(std::size_t completed, std::size_t total)>;
    // 打开或创建数据库文件
    enum class OpenMode
    {
        Create,
        Existing,
        ReadOnly,
        Build,
        ExclusiveExisting,
        Recover
    };
    explicit Database(const std::string& dbPath, OpenMode mode = OpenMode::Create,
                      std::vector<ImageRecord> *matchingRows = nullptr, double *readMs = nullptr,
                      bool includeUseCounts = true, const MatchingReadProgress &progress = {});
    ~Database();

    // 禁止拷贝（sqlite3* 独占所有权）
    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    // 是否成功打开
    bool isOpen() const;
    const std::string& path() const
    {
        return m_path;
    }
    const std::string& error() const
    {
        return m_error;
    }

    // 仅新库建立完整结构；已有库不修改结构
    bool createTables(int featureWidth = 180, int featureHeight = 320);
    const char *errorCode() const;

    // ——— 写操作 ———

    // 必须在调用者的批次事务内使用，确保素材、特征及修订号同时提交。
    bool insertImage(const ImageRecord &rec, const TextureFeatures &texture);
    bool inTransaction() const;
    bool advanceRevisions(bool features);
    std::string featureKey();
    std::string assetKey();
    bool checkIntegrity();
    std::vector<int> invalidFeatureIds(const RecordReadProgress &progress = {});
    bool readTextures(const std::vector<int> &ids, std::unordered_map<int, TextureFeatures> &out);

    // 颜色浏览缓存不参与马赛克匹配；路径更新只修改指定 ID 的位置。
    std::unordered_map<int, ImageColorOrder> imageColorOrders();
    bool saveImageColorOrder(int id, const ImageColorOrder& color);
    bool updateImagePath(int id, const std::string& oldPath, const std::string& newPath);

    // 删除单条记录（db-purge 用）
    bool removeImage(int id);
    bool removeImages(const std::vector<int> &ids);

    // ——— 读操作 ———

    // 去重：检查 hash 是否已存在
    bool existsByHash(const std::string& hash);

    // 粗筛：按 LAB-L 范围查询候选（用于马赛克匹配第一阶段）
    std::vector<ImageRecord> queryByLRange(double minL, double maxL, int limit = 200);

    // 轻量版：仅返回 id 列表（GPU 路径用，避免取 BLOB/长文本列）
    // sortByUse=true 按使用次数升序；GPU 路径无需排序可传 false 大幅加速
    std::vector<int> queryIdsByLRange(double minL, double maxL, int limit = 200,
                                       bool sortByUse = true);

    // 全库读取不能使用匹配亮度范围，CUDA 的黑白端点可能有微小浮点尾差。
    std::vector<ImageRecord> allRecords(bool includeUseCounts = true, const RecordReadProgress &progress = {})
    {
        return readRange(std::numeric_limits<double>::lowest(), std::numeric_limits<double>::max(),
                         totalCount() + 1, nullptr, includeUseCounts, progress);
    }

    std::vector<ImageRecord> metadataRecords(bool includeUseCounts = true, const RecordReadProgress &progress = {})
    {
        return readRange(std::numeric_limits<double>::lowest(), std::numeric_limits<double>::max(),
                         totalCount() + 1, nullptr, includeUseCounts, progress, false);
    }
    int totalCount();
    std::vector<std::array<double, 3>> averageColors(const RecordReadProgress &progress = {});

    // ——— 元数据 ———
    // 设置全局配置项（如 feature_w=180）；value 为任意字符串
    bool setMeta(const std::string& key, const std::string& value);
    // 读取配置项；若不存在则返回 defaultVal
    std::string getMeta(const std::string& key, const std::string& defaultVal = "");

    // ——— 使用统计 ———
    // 每个素材首次用于同一目标才计 run；每次成功生成都计 tile。
    bool recordRunUsage(const std::unordered_map<int, int>& imageUseCount,
                        const std::string& targetHash, const std::string& targetPath);
    // 查询使用统计：返回 (image_id, total_runs, total_tiles) 按 total_runs 降序
    std::vector<std::tuple<int, int, int>> topUsedImages(int limit = 50, bool sortByTiles = false);

private:
    sqlite3* m_db;
    sqlite3_stmt *m_insertStatement = nullptr;
    sqlite3_stmt *m_featureStatement = nullptr;
    sqlite3_stmt *m_textureStatement = nullptr;
    sqlite3_stmt *m_hashStatement = nullptr;
    sqlite3_stmt *m_pathStatement = nullptr;
    sqlite3_stmt *m_colorStatement = nullptr;
    sqlite3_stmt *prepareCached(sqlite3_stmt *&statement, const char *sql);
    std::unique_ptr<LibraryAccess> m_access;
    std::unique_ptr<LibraryPaths> m_paths;
    std::string m_path;
    std::string m_error;
    const char *m_errorCode = nullptr;
    bool m_exclusive = false, m_new = false;
    bool acquireLibraryAccess(bool exclusive);
    bool preflightFeatureSchema();
    bool openConnection(bool create, bool readOnly = false);
    bool validateSchema(std::vector<ImageRecord> *matchingRows, double *readMs, bool includeUseCounts,
                        const MatchingReadProgress &progress);
    bool readMatchingRows(std::vector<ImageRecord> &out, bool includeUseCounts, const MatchingReadProgress &progress);
    std::vector<ImageRecord> readRange(double minL, double maxL, int limit, bool *validated,
                                       bool includeUseCounts, const RecordReadProgress &progress = {}, bool withGrid = true);
    void closeConnection();

    // 执行无结果集 SQL（CREATE / INSERT / DELETE）
    bool exec(const std::string& sql);

public:
    // 事务控制
    bool beginTransaction() { return exec("BEGIN TRANSACTION"); }
    // 路径事务先持久化 WAL，提交后才能移除文件系统恢复清单。
    bool beginImmediateTransaction()
    {
        return exec("PRAGMA synchronous=FULL") && exec("BEGIN IMMEDIATE");
    }
    bool commitTransaction() { return exec("COMMIT"); }
    bool rollbackTransaction()
    {
        return exec("ROLLBACK");
    }
private:


};

} // namespace mosaicraft
