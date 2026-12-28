#pragma once

#include "libraries/LibraryRegistry.h"

#include <QWidget>

class QCheckBox;
class QComboBox;
class QFormLayout;
class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;

class LibrarySettingsWidget final : public QWidget
{
    Q_OBJECT

public:
    explicit LibrarySettingsWidget(QWidget *parent = nullptr);

    void setEntry(const LibraryEntry &entry, const QSize &fallbackSummarySize = {});
    void applyCapabilities(const DesktopCapabilities &capabilities);
    void setBusy(bool busy);
    bool isDirty() const { return m_dirty; }
    bool validateAndBuild(LibraryEntry &out, QString &error) const;
    void resetToLoaded();

Q_SIGNALS:
    void saveRequested(const LibraryEntry &updated);
    void removeRequested(const QString &id);
    void openRootRequested(const QString &root);

private:
    void markDirty(bool dirty);
    void updateVisibility();
    void restoreChoice(QComboBox *box, const QString &value, const QString &label);
    static QString deviceLabel(const QString &id);

    LibraryEntry m_loaded;
    bool m_dirty = false;
    bool m_busy = false;
    bool m_loading = false;

    QLabel *m_typeBadge = nullptr;
    QLineEdit *m_name = nullptr;
    QLineEdit *m_root = nullptr;
    QPushButton *m_openRoot = nullptr;
    QLineEdit *m_source = nullptr;
    QPushButton *m_browseSource = nullptr;
    QWidget *m_sourceRow = nullptr;
    QFormLayout *m_basicForm = nullptr;

    QWidget *m_dimensionsRow = nullptr;
    QComboBox *m_presets = nullptr;
    QSpinBox *m_width = nullptr;
    QSpinBox *m_height = nullptr;
    QComboBox *m_crop = nullptr;
    QComboBox *m_device = nullptr;
    QCheckBox *m_recursive = nullptr;
    QCheckBox *m_startupCheck = nullptr;
    QFormLayout *m_normForm = nullptr;

    QSpinBox *m_jpeg = nullptr;
    QSpinBox *m_png = nullptr;
    QSpinBox *m_webp = nullptr;

    QLabel *m_error = nullptr;
    QPushButton *m_removeButton = nullptr;
    QPushButton *m_resetButton = nullptr;
    QPushButton *m_saveButton = nullptr;
};
