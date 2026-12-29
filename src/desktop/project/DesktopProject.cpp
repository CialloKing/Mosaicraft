#include "DesktopProject.h"
#include "third_party/miniz/miniz.h"

#include <QBuffer>
#include <QFile>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QScopeGuard>
#include <QtEndian>

#include <climits>

namespace
{
constexpr auto projectType = "mosaicraft-desktop-project";
constexpr auto documentName = "project.json";
constexpr auto metadataName = "preview/metadata.json";
constexpr auto idsName = "preview/imageIds.bin";
constexpr auto overviewName = "preview/overview.png";
constexpr qint64 MiB = 1024 * 1024;
constexpr qint64 archiveLimit = 100 * MiB, documentLimit = 16 * MiB, metadataLimit = 65536;
constexpr qint64 idsLimit = 64 * MiB, pngLimit = 16 * MiB;

bool validBody(const QJsonObject &body, int version)
{
    return body["type"].toString() == projectType && body["schemaVersion"].toInt() == version;
}

bool validDimensions(const DesktopPreviewInfo &info, qsizetype edits)
{
    const auto cells = qint64(info.grid.width()) * info.grid.height();
    return !info.grid.isEmpty() && !info.tile.isEmpty() && edits <= cells &&
           cells <= idsLimit / 4 - edits &&
           qint64(info.grid.width()) * info.tile.width() <= INT_MAX &&
           qint64(info.grid.height()) * info.tile.height() <= INT_MAX;
}

QByteArray encodeMetadata(const DesktopPreviewInfo &info)
{
    const auto &source = info.identity;
    return QJsonDocument(QJsonObject{
        {"schemaVersion", 1}, {"columns", info.grid.width()}, {"rows", info.grid.height()},
        {"tileWidth", info.tile.width()}, {"tileHeight", info.tile.height()}, {"targetBlend", info.targetBlend},
        {"seed", info.seed}, {"layout", info.layout}, {"matchingKey", info.matchingKey}, {"threads", info.threads},
        {"targetVersion", QString::number(source.targetVersion)}, {"libraryVersion", QString::number(source.libraryVersion)},
        {"assetDigest", QString::fromStdString(source.assetDigest)},
        {"featureBackend", QString::fromStdString(source.featureBackend)},
        {"scoreBackend", QString::fromStdString(source.scoreBackend)}}).toJson();
}

bool decodeMetadata(const QJsonObject &data, DesktopPreviewInfo &info)
{
    info.grid = {data["columns"].toInt(), data["rows"].toInt()};
    info.tile = {data["tileWidth"].toInt(), data["tileHeight"].toInt()};
    info.seed = data["seed"].toInteger(-1);
    info.targetBlend = data["targetBlend"].toDouble(-1);
    info.layout = data["layout"].toString();
    info.matchingKey = data["matchingKey"].toString();
    info.threads = data["threads"].toInt(-1);
    auto &source = info.identity;
    bool targetOk = false, libraryOk = false;
    source.targetVersion = data["targetVersion"].toString().toULongLong(&targetOk);
    source.libraryVersion = data["libraryVersion"].toString().toULongLong(&libraryOk);
    source.assetDigest = data["assetDigest"].toString().toStdString();
    source.featureBackend = data["featureBackend"].toString().toStdString();
    source.scoreBackend = data["scoreBackend"].toString().toStdString();
    return data["schemaVersion"].toInt() == 1 && info.seed >= 0 && info.seed <= UINT32_MAX &&
           info.targetBlend >= 0 && info.targetBlend <= 1 && !info.layout.isEmpty() &&
           info.threads >= 0 && info.threads <= 256 && targetOk && libraryOk && source.assetDigest.size() == 64;
}

// Signed little-endian IDs in row-major order, followed by one original ID per edit in project.json order.
QByteArray encodeIds(const DesktopProject &project)
{
    const auto &info = *project.preview;
    const auto edits = project.body["edits"].toArray();
    if (!project.imageIds || !validDimensions(info, edits.size()) ||
        project.imageIds->size() != size_t(info.grid.width()) * info.grid.height())
    {
        return {};
    }
    const auto cells = qsizetype(project.imageIds->size());
    QByteArray bytes((cells + edits.size()) * 4, Qt::Uninitialized);
    auto *out = bytes.data();
    qToLittleEndian<qint32>(project.imageIds->data(), cells, out);
    out += cells * 4;
    for (const auto &item : edits)
    {
        const auto position = item.toObject()["position"].toInteger(-1);
        const auto found = info.identity.originals.find(size_t(position));
        if (position < 0 || position >= cells || found == info.identity.originals.end())
        {
            return {};
        }
        qToLittleEndian<qint32>(found->second, out);
        out += 4;
    }
    return bytes;
}

bool decodePreview(DesktopProject &project, const QByteArray &metadata, const QByteArray &ids, QByteArray png)
{
    DesktopPreviewInfo info;
    const auto edits = project.body["edits"].toArray();
    if (!decodeMetadata(QJsonDocument::fromJson(metadata).object(), info) || !validDimensions(info, edits.size()))
    {
        return false;
    }
    const auto cells = qsizetype(info.grid.width()) * info.grid.height();
    if (ids.size() != (cells + edits.size()) * 4)
    {
        return false;
    }
    QBuffer buffer(&png);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer, "png");
    reader.setAutoDetectImageFormat(false);
    const auto size = reader.size();
    if (size.isEmpty() || size.width() > 1800 || size.height() > 1800)
    {
        return false;
    }
    auto overview = reader.read();
    if (overview.isNull() || overview.size() != size)
    {
        return false;
    }
    auto imageIds = std::make_shared<std::vector<int>>(size_t(cells));
    qFromLittleEndian<qint32>(ids.constData(), cells, imageIds->data());
    auto *original = ids.constData() + cells * 4;
    for (const auto &item : edits)
    {
        const auto edit = item.toObject();
        const auto position = edit["position"].toInteger(-1);
        if (position < 0 || position >= cells || edit["imageId"].toInt() != (*imageIds)[position] ||
            !info.identity.originals.emplace(size_t(position), qFromLittleEndian<qint32>(original)).second)
        {
            return false;
        }
        original += 4;
    }
    project.preview = std::move(info);
    project.imageIds = std::move(imageIds);
    project.overview = std::move(overview);
    return true;
}
}

DesktopProject readDesktopProject(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
    {
        return {};
    }
    const bool zipped = file.peek(4) == QByteArrayLiteral("PK\x03\x04");
    const auto limit = zipped ? archiveLimit : documentLimit;
    if (file.size() <= 0 || file.size() > limit)
    {
        return {};
    }
    const auto contents = file.read(limit + 1);
    if (contents.size() > limit || file.error() != QFile::NoError)
    {
        return {};
    }
    DesktopProject project;
    if (!zipped)
    {
        project.body = QJsonDocument::fromJson(contents).object();
        return validBody(project.body, 1) ? project : DesktopProject{};
    }

    mz_zip_archive zip{};
    if (!mz_zip_reader_init_mem(&zip, contents.constData(), size_t(contents.size()), MZ_ZIP_FLAG_DO_NOT_SORT_CENTRAL_DIRECTORY))
    {
        return {};
    }
    const auto cleanup = qScopeGuard([&] { mz_zip_reader_end(&zip); });
    const auto count = mz_zip_reader_get_num_files(&zip);
    if (count > 4)
    {
        return {};
    }
    QHash<QByteArray, mz_uint> entries;
    for (mz_uint i = 0; i < count; ++i)
    {
        char name[64];
        const auto length = mz_zip_reader_get_filename(&zip, i, nullptr, 0);
        if (!length || length > sizeof(name) || mz_zip_reader_get_filename(&zip, i, name, sizeof(name)) != length)
        {
            return {};
        }
        const QByteArray key(name, length - 1);
        if ((key != documentName && key != metadataName && key != idsName && key != overviewName) ||
            entries.contains(key))
        {
            return {};
        }
        entries.insert(key, i);
    }
    const auto extract = [&](const char *name, mz_uint64 maxBytes) -> QByteArray
    {
        const auto entry = entries.constFind(name);
        mz_zip_archive_file_stat stat{};
        if (entry == entries.cend() || !mz_zip_reader_file_stat(&zip, *entry, &stat) ||
            !stat.m_uncomp_size || stat.m_uncomp_size > maxBytes || stat.m_comp_size > zip.m_archive_size ||
            !mz_zip_validate_file(&zip, *entry, MZ_ZIP_FLAG_VALIDATE_HEADERS_ONLY))
        {
            return {};
        }
        QByteArray bytes(qsizetype(stat.m_uncomp_size), Qt::Uninitialized);
        if (!mz_zip_reader_extract_to_mem(&zip, *entry, bytes.data(), size_t(bytes.size()), 0))
        {
            return {};
        }
        return bytes;
    };
    project.body = QJsonDocument::fromJson(extract(documentName, documentLimit)).object();
    if (!validBody(project.body, 2))
    {
        return {};
    }
    if (count > 1)
    {
        project.damagedPreview = count != 4 ||
            !decodePreview(project, extract(metadataName, metadataLimit), extract(idsName, idsLimit),
                           extract(overviewName, pngLimit));
    }
    return project;
}

bool writeDesktopProject(const QString &path, const DesktopProject &project, QString &error)
{
    auto body = project.body;
    body["type"] = projectType;
    body["schemaVersion"] = 2;
    const auto document = QJsonDocument(body).toJson();
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly))
    {
        error = file.errorString();
        return false;
    }
    mz_zip_archive zip{};
    zip.m_pIO_opaque = &file;
    zip.m_pWrite = [](void *opaque, mz_uint64 offset, const void *data, size_t length) -> size_t
    {
        auto &output = *static_cast<QSaveFile *>(opaque);
        if (offset > archiveLimit || length > archiveLimit - offset || offset != mz_uint64(output.pos()))
        {
            return 0;
        }
        return output.write(static_cast<const char *>(data), qint64(length)) == qint64(length) ? length : 0;
    };
    if (!mz_zip_writer_init(&zip, 0))
    {
        return false;
    }
    const auto cleanup = qScopeGuard([&] { mz_zip_writer_end(&zip); });
    const auto add = [&](const char *name, const QByteArray &bytes, qint64 limit, mz_uint level)
    {
        return !bytes.isEmpty() && bytes.size() <= limit &&
               mz_zip_writer_add_mem(&zip, name, bytes.constData(), size_t(bytes.size()), level);
    };
    bool ok = add(documentName, document, documentLimit, MZ_DEFAULT_LEVEL);
    if (ok && project.preview)
    {
        QBuffer png;
        ok = png.open(QIODevice::WriteOnly) && project.overview.save(&png, "PNG") &&
             add(metadataName, encodeMetadata(*project.preview), metadataLimit, MZ_DEFAULT_LEVEL) &&
             add(idsName, encodeIds(project), idsLimit, MZ_DEFAULT_LEVEL) &&
             add(overviewName, png.data(), pngLimit, MZ_NO_COMPRESSION);
    }
    if (!ok || !mz_zip_writer_finalize_archive(&zip) || !file.commit())
    {
        error = file.error() == QFile::NoError ? QString{} : file.errorString();
        return false;
    }
    return true;
}
