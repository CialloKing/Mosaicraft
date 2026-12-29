#include "LibraryStitchWidget.h"
#include "core/runtime/platform/UnicodeIO.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QSpinBox>
#include <QString>
#include <QStringLiteral>
#include <QToolButton>

#include <algorithm>

void LibraryStitchWidget::exportImage()
{
    if (!m_layout)
    {
        return;
    }
    mosaicraft::LibraryStitchRequest request;
    request.dbPath = m_database.toStdString();
    request.version = m_layout->version;
    request.layout = currentOptions();
    request.format = m_format->currentData().toString().toStdString();
    request.quality = m_quality->value();
    request.pngLevel = m_pngLevel->value();
    request.threads = m_threads->value();
    request.thumbnail = m_thumbnail->isChecked();
    const auto extension = QString::fromStdString(request.format);
    const auto selected = QFileDialog::getSaveFileName(window(), tr("保存图库拼接图"),
        QDir::home().filePath(QStringLiteral("gallery.") + extension),
        QStringLiteral("%1 (*.%2)").arg(m_format->currentText(), extension), nullptr, QFileDialog::DontConfirmOverwrite);
    if (selected.isEmpty())
    {
        return;
    }
    request.outputPath = mosaicraft::detail::outputPathForFormat(selected.toStdString(), request.format);
    const auto target = mosaicraft::u8path(request.outputPath);
    auto preview = target;
    preview.replace_extension();
    preview += "_preview.jpg";
    if (QFileInfo::exists(QString::fromStdString(request.outputPath)) ||
        (request.thumbnail && QFileInfo::exists(QString::fromStdString(mosaicraft::pathToUtf8(preview)))))
    {
        if (QMessageBox::question(window(), tr("导出拼接图"), tr("输出文件已存在。替换现有文件？")) != QMessageBox::Yes)
        {
            return;
        }
        request.overwrite = true;
    }
    m_tasks.cancel(m_previewTask);
    m_previewTask = 0;
    setExporting(true);
    const QPointer<LibraryStitchWidget> self(this);
    m_exportTask = m_tasks.submit([request](auto &, auto &runtime)
    {
        return mosaicraft::exportLibraryStitch(request, runtime);
    }, [self](quint64 id, DesktopTaskResult result)
    {
        if (!self || self->m_exportTask != id)
        {
            return;
        }
        self->m_exportTask = 0;
        self->setExporting(false);
        const auto &status = std::get<mosaicraft::ServiceResult>(result);
        const auto &diagnostic = status.runtime.diagnostic.message;
        self->m_message->setText(status.ok ? tr("已保存拼接图。") :
            QString::fromStdString(diagnostic.empty() ? status.message : diagnostic));
        if (status.runtime.diagnostic.code == "preview_conflict")
        {
            self->queueLayout();
        }
        self->m_previewDelay.start();
    }, [self](quint64 id, const mosaicraft::ProgressSnapshot &update)
    {
        if (self && self->m_exportTask == id)
        {
            const auto percent = update.stagePercent();
            self->m_progress->setRange(0, percent ? 100 : 0);
            self->m_progress->setValue(percent ? qRound(*percent) : 0);
        }
    });
}

void LibraryStitchWidget::setExporting(bool active)
{
    m_layoutControls->setEnabled(!active);
    m_outputControls->setEnabled(!active);
    m_exportButton->setEnabled(true);
    m_exportButton->setText(active ? tr("取消导出") : tr("导出拼接图…"));
    m_progress->setVisible(active);
    m_progress->setRange(0, 0);
    if (active)
    {
        m_message->setText(tr("正在导出图库拼接图…"));
    }
    else
    {
        updateFormat();
    }
}
