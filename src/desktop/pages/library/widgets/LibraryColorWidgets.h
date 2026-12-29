#pragma once

#include <QColor>
#include <QJsonObject>
#include <QString>
#include <QVector>
#include <QWidget>

#include <array>

struct LibraryHueGroup
{
    const char *name;
    const char *color;
    int first;
    int bins;

    QColor coverageColor(int band) const;
};

constexpr std::array<LibraryHueGroup, 13> kLibraryHueGroups{{
    {QT_TRANSLATE_NOOP("MainWindow", "红色"), "#d96560", 1, 2},
    {QT_TRANSLATE_NOOP("MainWindow", "橙色"), "#d68b50", 3, 3},
    {QT_TRANSLATE_NOOP("MainWindow", "黄色"), "#c7ad57", 6, 1},
    {QT_TRANSLATE_NOOP("MainWindow", "黄绿色"), "#a8b858", 7, 2},
    {QT_TRANSLATE_NOOP("MainWindow", "绿色"), "#79ad62", 9, 2},
    {QT_TRANSLATE_NOOP("MainWindow", "青绿色"), "#57aa8e", 11, 2},
    {QT_TRANSLATE_NOOP("MainWindow", "青色"), "#54a5b4", 13, 3},
    {QT_TRANSLATE_NOOP("MainWindow", "蓝色"), "#6c9cdb", 16, 3},
    {QT_TRANSLATE_NOOP("MainWindow", "蓝紫色"), "#858cdb", 19, 1},
    {QT_TRANSLATE_NOOP("MainWindow", "紫色"), "#a184d2", 20, 1},
    {QT_TRANSLATE_NOOP("MainWindow", "品红色"), "#c279c2", 21, 2},
    {QT_TRANSLATE_NOOP("MainWindow", "玫红色"), "#d1729a", 23, 2},
    {QT_TRANSLATE_NOOP("MainWindow", "中性色"), "#90949c", 0, 0}
}};

class HueRibbonWidget final : public QWidget
{
    Q_OBJECT

public:
    explicit HueRibbonWidget(QWidget *parent = nullptr);
    void setCounts(const std::array<qint64, 13> &counts, const QStringList &names);

Q_SIGNALS:
    void clicked();

protected:
    void paintEvent(QPaintEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    bool event(QEvent *event) override;

private:
    std::array<qint64, 13> m_counts{};
    QStringList m_names;
    qint64 m_total = 0;
};

class ToneBarWidget final : public QWidget
{
    Q_OBJECT

public:
    explicit ToneBarWidget(QWidget *parent = nullptr);
    void setFractions(double darkPct, double midPct, double brightPct);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    double m_dark = 0.0;
    double m_mid = 0.0;
    double m_bright = 0.0;
};

class HueBarListWidget final : public QWidget
{
    Q_OBJECT

public:
    explicit HueBarListWidget(QWidget *parent = nullptr);
    void setData(const std::array<qint64, 13> &counts, qint64 total, const QStringList &names);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    std::array<qint64, 13> m_counts{};
    QStringList m_names;
    qint64 m_total = 0;
};

class LightnessHistWidget final : public QWidget
{
    Q_OBJECT

public:
    explicit LightnessHistWidget(QWidget *parent = nullptr);
    void setCounts(const std::array<qint64, 8> &counts);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    std::array<qint64, 8> m_counts{};
};

class LabGamutPlotWidget final : public QWidget
{
    Q_OBJECT

public:
    explicit LabGamutPlotWidget(QWidget *parent = nullptr);
    void setBins(const QVector<qint64> &abBins);
    void setSliceLightness(int lightness);
    void setFullCoords(bool full);

protected:
    void paintEvent(QPaintEvent *event) override;
    bool event(QEvent *event) override;

private:
    void rebuildGamutCache();
    void computeRange(double &aMin, double &aMax, double &bMin, double &bMax) const;

    QVector<qint64> m_bins;
    int m_lightness = 65;
    bool m_fullCoords = false;
    QImage m_gamutBg;
    bool m_bgDirty = true;
};

class ChromaBreakdownWidget final : public QWidget
{
    Q_OBJECT

public:
    explicit ChromaBreakdownWidget(QWidget *parent = nullptr);
    void setData(const std::array<std::array<qint64, 3>, 12> &hueChroma, qint64 grayCount,
                 qint64 total, const QStringList &names);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    std::array<std::array<qint64, 3>, 12> m_hueChroma{};
    QStringList m_names;
    qint64 m_gray = 0;
    qint64 m_total = 0;
};
