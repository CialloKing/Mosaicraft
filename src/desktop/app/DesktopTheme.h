#pragma once

#include <QColor>
#include <QObject>

#include <functional>

class QAbstractButton;
class QEvent;
class QSettings;
class QWidget;

class DesktopTheme final : public QObject
{
    Q_OBJECT

public:
    struct Scheme
    {
        const char *key;
        const char *label;
        QColor window, canvas, panel, well, field, hover, selected;
        QColor border, divider, text, heading, muted, disabled;
        bool light() const
        {
            return window.lightness() > 127;
        }
        QColor danger() const
        {
            return light() ? 0x8a1717 : 0xff9991;
        }
        QColor warning() const
        {
            return light() ? 0x683800 : 0xffce70;
        }
    };

    struct Accent
    {
        const char *key;
        const char *label;
        QColor fill, hover, outline;
    };

    static const Scheme schemes[4];
    static const Accent accents[4];
    const Scheme &scheme() const
    {
        return schemes[schemeIndex];
    }
    const Accent &accent() const
    {
        return accents[accentIndex];
    }

    QColor outline() const
    {
        return scheme().light() ? accent().hover : accent().outline;
    }

    void restore(const QSettings &settings);
    void save(QSettings &settings) const;
    void apply(int scheme, int accent);
    void bind(QObject *context, const std::function<void()> &refresh);
    static void setTone(QWidget *widget, const QString &tone);
    void bindStyle(QWidget *widget, const QString &resource);
    void bindIcon(QAbstractButton *button, const QString &resource);

Q_SIGNALS:
    void changed();

protected:
#ifdef Q_OS_WIN
    bool eventFilter(QObject *watched, QEvent *event) override;
#endif

private:
    bool initialized = false;
#ifdef Q_OS_WIN
    bool captionFilterInstalled = false;
#endif
    int schemeIndex = 1;
    int accentIndex = 0;
};

DesktopTheme &desktopTheme();
