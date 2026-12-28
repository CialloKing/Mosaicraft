#pragma once

#include <QFrame>
#include <QPixmap>
#include <QString>
#include <QToolButton>

class QLabel;

struct LibraryCardData
{
    QString id;
    QString name;
    QString metaText;
    QString statusText;
    QString toolTip;
    QPixmap thumbnail;
    bool managed = false;
    bool isDefault = false;
    bool available = false;
    bool canPrimaryOp = false;
    bool canOpenDir = false;
    bool canSetDefault = false;
    bool selected = false;
    bool busy = false;
    int statusTone = 0; // 0 = neutral/unchecked, 1 = healthy, 2 = warning, 3 = error/unavailable
};

class StitchThumbCanvas final : public QWidget
{
    Q_OBJECT

public:
    explicit StitchThumbCanvas(QWidget *parent = nullptr);
    void setPixmap(const QPixmap &pixmap);
    void setUnavailable(bool unavailable);
    void setInteractive(bool interactive);
    void setTopCornerRadius(qreal radius);

Q_SIGNALS:
    void clicked();

protected:
    void paintEvent(QPaintEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void enterEvent(QEnterEvent *event) override;
    void leaveEvent(QEvent *event) override;

private:
    QPixmap m_pixmap;
    qreal m_topRadius = 7.0;
    bool m_unavailable = false;
    bool m_interactive = false;
    bool m_hovered = false;
};

class LibraryCardWidget final : public QFrame
{
    Q_OBJECT

public:
    explicit LibraryCardWidget(QWidget *parent = nullptr);
    void setData(const LibraryCardData &data);
    void setThumbnail(const QPixmap &pixmap);
    const QString &libraryId() const { return m_id; }

Q_SIGNALS:
    void selected(const QString &id);
    void setDefaultRequested(const QString &id);
    void primaryActionRequested(const QString &id);
    void openDirRequested(const QString &id);
    void settingsRequested(const QString &id);
    void contextMenuRequested(const QString &id, const QPoint &globalPos);

protected:
    void mousePressEvent(QMouseEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;

private:
    void updateIcons();

    QString m_id;
    bool m_default = false;
    bool m_managed = false;
    StitchThumbCanvas *m_thumb = nullptr;
    QLabel *m_name = nullptr;
    QLabel *m_typeBadge = nullptr;
    QLabel *m_meta = nullptr;
    QLabel *m_statusDot = nullptr;
    QLabel *m_statusText = nullptr;
    QToolButton *m_pinButton = nullptr;
    QToolButton *m_primaryButton = nullptr;
    QToolButton *m_folderButton = nullptr;
    QToolButton *m_settingsButton = nullptr;
};

class MiniLibraryButton final : public QToolButton
{
    Q_OBJECT

public:
    explicit MiniLibraryButton(QWidget *parent = nullptr);
    void setData(const LibraryCardData &data);
    void setThumbnail(const QPixmap &pixmap);
    const QString &libraryId() const { return m_id; }

Q_SIGNALS:
    void selected(const QString &id);
    void contextMenuRequested(const QString &id, const QPoint &globalPos);

protected:
    void paintEvent(QPaintEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;

private:
    QString m_id;
    QPixmap m_pixmap;
    bool m_selected = false;
    bool m_unavailable = false;
    int m_statusTone = 0;
};
