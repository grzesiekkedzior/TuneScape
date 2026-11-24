#include "include/theme.h"

#include <QFile>
#include <QIconEngine>
#include <QPainter>
#include <QPalette>
#include <QSettings>
#include <QVariant>
#include <utility>

namespace {
constexpr auto IconColorProperty = "tunescape.controlIconColor";
constexpr auto RecordingColorProperty = "tunescape.recordingIconColor";
constexpr auto MenuColorProperty = "tunescape.menuIconColor";
enum class IconRole { Control, Recording, Menu };

class MonochromeIconEngine : public QIconEngine
{
public:
    MonochromeIconEngine(const QString &path, const QColor &foreground, IconRole role = IconRole::Control)
        : m_source(path), m_foreground(foreground), m_role(role) {}
    QIconEngine *clone() const override { return new MonochromeIconEngine(*this); }
    bool isNull() override { return m_source.isNull(); }
    QPixmap pixmap(const QSize &size, QIcon::Mode mode, QIcon::State) override
    {
        auto result = m_source.pixmap(size, 1.0, QIcon::Normal);
        if (result.isNull())
            return result;
        auto color = m_foreground.isValid() ? m_foreground : qApp->property(IconColorProperty).value<QColor>();
        bool nativeMenuPalette = false;
        if (m_role == IconRole::Recording) {
            color = qApp->property(RecordingColorProperty).value<QColor>();
            if (!color.isValid()) {
                if (QApplication::palette().color(QPalette::Button).lightnessF() < 0.5)
                    color = QColor("#ff8585");
                else
                    return m_source.pixmap(size, 1.0, mode);
            }
        } else if (m_role == IconRole::Menu) {
            color = qApp->property(MenuColorProperty).value<QColor>();
            if (!color.isValid()) {
                nativeMenuPalette = true;
                const auto role = mode == QIcon::Active || mode == QIcon::Selected ? QPalette::HighlightedText : QPalette::WindowText;
                color = QApplication::palette().color(mode == QIcon::Disabled ? QPalette::Disabled : QPalette::Active, role);
            }
        }
        if (!color.isValid())
            color = QApplication::palette().color(mode == QIcon::Disabled ? QPalette::Disabled : QPalette::Active,
                                                  QPalette::ButtonText);
        else if (mode == QIcon::Disabled && !nativeMenuPalette)
            color.setAlphaF(0.55);
        QPainter painter(&result);
        painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
        painter.fillRect(result.rect(), color);
        return result;
    }
    void paint(QPainter *painter, const QRect &rect, QIcon::Mode mode, QIcon::State state) override
    {
        const auto pixels = rect.size() * painter->device()->devicePixelRatioF();
        painter->drawPixmap(rect, pixmap(pixels, mode, state));
    }
private:
    QIcon m_source;
    QColor m_foreground;
    IconRole m_role = IconRole::Control;
};
}

Theme::Theme(QApplication &application, QObject *parent, QString themeDirectory)
    : QObject(parent)
    , m_application(application)
    , m_themeDirectory(std::move(themeDirectory))
{
    const Type savedTheme = loadSavedTheme();

    if (!applyTheme(savedTheme) && !applyTheme(Type::System)) {
        // A missing resource must leave a usable native UI, never a path interpreted as QSS.
        m_application.setProperty(IconColorProperty, {});
        m_application.setProperty(RecordingColorProperty, {});
        m_application.setProperty(MenuColorProperty, {});
        m_application.setStyleSheet({});
    }
}

Theme::Type Theme::currentTheme() const
{
    return m_currentTheme;
}

bool Theme::applyTheme(Type theme)
{
    const QString path = themePath(theme);
    const QString controls = loadStyleSheet(m_themeDirectory + "/Controls.qss");
    const QString styleSheet = loadStyleSheet(path);

    if (controls.isEmpty() || styleSheet.isEmpty())
        return false;

    QColor iconColor;
    if (theme == Type::Dark)
        iconColor = QColor("#ffffff");
    else if (theme == Type::Classic || theme == Type::Cyberpunk)
        iconColor = QColor("#080a0f");
    m_application.setProperty(IconColorProperty, iconColor);
    QColor recordingColor;
    if (theme == Type::Dark) recordingColor = QColor("#ff8585");
    else if (theme == Type::Classic) recordingColor = QColor("#cf0808");
    else if (theme == Type::Cyberpunk) recordingColor = QColor("#b80000");
    m_application.setProperty(RecordingColorProperty, recordingColor);
    QColor menuColor;
    if (theme == Type::Dark) menuColor = QColor("#ffffff");
    else if (theme == Type::Classic) menuColor = QColor("#000000");
    else if (theme == Type::Cyberpunk) menuColor = QColor("#e6fbff");
    m_application.setProperty(MenuColorProperty, menuColor);
    m_application.setStyleSheet(controls + '\n' + styleSheet);
    m_currentTheme = theme;

    saveTheme(theme);
    emit themeChanged(theme);

    return true;
}

QString Theme::themePath(Type theme) const
{
    switch (theme) {
    case Type::System:
        return m_themeDirectory + '/' + QString::fromLatin1(SystemThemePath);

    case Type::Dark:
        return m_themeDirectory + '/' + QString::fromLatin1(DarkThemePath);

    case Type::Classic:
        return m_themeDirectory + '/' + QString::fromLatin1(ClassicThemePath);

    case Type::Cyberpunk:
        return m_themeDirectory + '/' + QString::fromLatin1(CyberpunkThemePath);
    }

    return m_themeDirectory + '/' + QString::fromLatin1(SystemThemePath);
}

QString Theme::loadStyleSheet(const QString &path) const
{
    if (path.isEmpty())
        return {};

    QFile file(path);

    if (!file.open(QFile::ReadOnly | QFile::Text)) {
        qWarning() << "Unable to open theme file:" << path;
        return {};
    }

    const auto contents = file.readAll();
    if (file.error() != QFile::NoError || contents.trimmed().isEmpty())
        return {};
    return QString::fromUtf8(contents);
}

Theme::Type Theme::loadSavedTheme() const
{
    QSettings settings(QString::fromLatin1(SettingsFile), QSettings::IniFormat);

    const QString savedTheme
        = settings.value(QString::fromLatin1(ThemeProperty), QStringLiteral("system")).toString();

    return themeFromString(savedTheme);
}

void Theme::saveTheme(Type theme) const
{
    QSettings settings(QString::fromLatin1(SettingsFile), QSettings::IniFormat);

    settings.setValue(QString::fromLatin1(ThemeProperty), themeToString(theme));

    settings.sync();
}

QString Theme::themeToString(Type theme)
{
    switch (theme) {
    case Type::System:
        return QStringLiteral("system");

    case Type::Dark:
        return QStringLiteral("dark");

    case Type::Classic:
        return QStringLiteral("classic");

    case Type::Cyberpunk:
        return QStringLiteral("cyberpunk");
    }

    return QStringLiteral("system");
}

Theme::Type Theme::themeFromString(const QString &value)
{
    const QString normalizedValue = value.trimmed().toLower();

    if (normalizedValue == QStringLiteral("dark"))
        return Type::Dark;

    if (normalizedValue == QStringLiteral("classic"))
        return Type::Classic;

    if (normalizedValue == QStringLiteral("cyberpunk"))
        return Type::Cyberpunk;

    return Type::System;
}

QColor Theme::playingRowColor() const
{
    switch (m_currentTheme) {
    case Type::System:
        return QColor("#dff5ff");

    case Type::Dark:
        return QColor("#926819"); // White delegate text needs contrast on the playing row.

    case Type::Classic:
        return QColor("#d9ead3");

    case Type::Cyberpunk:
        return QColor("#00f0ff");
    }

    return QColor("#dff5ff");
}

QIcon Theme::monochromeIcon(const QString &path, const QColor &foreground)
{
    return QIcon(new MonochromeIconEngine(path, foreground));
}

QIcon Theme::recordingIcon(const QString &path)
{
    return QIcon(new MonochromeIconEngine(path, {}, IconRole::Recording));
}

QIcon Theme::menuIcon(const QString &path)
{
    return QIcon(new MonochromeIconEngine(path, {}, IconRole::Menu));
}
