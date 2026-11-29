#include "include/theme.h"
#include "include/IniSettings.h"

#include <QFile>
#include <QIconEngine>
#include <QPainter>
#include <QPalette>
#include <QSettings>
#include <QVariant>
#include <utility>

namespace {
constexpr auto AccentColorProperty = "tunescape.accentIconColor";
constexpr auto IconColorProperty = "tunescape.controlIconColor";
constexpr auto RecordingColorProperty = "tunescape.recordingIconColor";
constexpr auto MenuColorProperty = "tunescape.menuIconColor";
constexpr auto PanelColorProperty = "tunescape.panelIconColor";
constexpr auto PanelRecordingColorProperty = "tunescape.panelRecordingIconColor";
enum class IconRole { Control, Recording, Menu, Panel, PanelRecording, Accent };

struct ShellColors {
    QColor background, sidebar, surface, line, text, muted, hover, selected, accent, record;
    QColor playing = {}, accentText = {};
};

QColor tint(const QColor &base, const QColor &ink, qreal amount)
{
    return QColor::fromRgbF(base.redF() + (ink.redF() - base.redF()) * amount,
                            base.greenF() + (ink.greenF() - base.greenF()) * amount,
                            base.blueF() + (ink.blueF() - base.blueF()) * amount);
}

ShellColors shellColors(Theme::Type type, const QPalette &system)
{
    switch (type) {
    case Theme::Type::Dark:
        return {"#121722", "#171d2b", "#1e2534", "#343d50", "#f1f3fb", "#b6c0d5",
                "#222a3a", "#303960", "#5264dc", "#ff898e"};
    case Theme::Type::Classic:
        return {"#f7f5f0", "#eeebe3", "#fffefa", "#d4cfc3", "#222b2a", "#555f5b",
                "#eae8df", "#d7e8dc", "#347458", "#a72235"};
    case Theme::Type::Cyberpunk:
        return {"#101321", "#1c1529", "#242037", "#4b3a5c", "#f2ecff", "#c9b8dc",
                "#28253d", "#343252", "#246981", "#ff8cac"};
    case Theme::Type::Nordic:
        return {"#2e3440", "#252b35", "#3b4252", "#566174", "#eceff4", "#b4bfce",
                "#434d60", "#4b596e", "#88c0d0", "#ff898e", "#344f5a", "#252b35"};
    case Theme::Type::Graphite:
        return {"#202020", "#171717", "#303030", "#555555", "#f0f0f0", "#b5b5b5",
                "#383838", "#4a4a4a", "#b0b0b0", "#ff797e", "#404040", "#171717"};
    case Theme::Type::Ivory:
        return {"#f2efe8", "#e7e2d8", "#ffffff", "#b6ac9d", "#38342e", "#696052",
                "#e8e3d9", "#dfcfb8", "#98744c", "#b32135", "#ece1ca", "#ffffff"};
    case Theme::Type::Obsidian:
        return {"#141414", "#0c0c0c", "#232323", "#55483b", "#f1e9df", "#b5a89b",
                "#302a24", "#493c30", "#d49a58", "#ff797e", "#35352c", "#141414"};
    case Theme::Type::System: {
        const auto base = system.color(QPalette::Base);
        const auto text = system.color(QPalette::Text);
        const auto highlight = system.color(QPalette::Highlight);
        return {base, system.color(QPalette::Window), tint(base, text, 0.045), tint(base, text, 0.25),
                text, tint(base, text, 0.74), tint(base, text, 0.07), tint(base, highlight, 0.23),
                QColor("#3e62bd"), QColor(base.lightnessF() < 0.5 ? "#ff898e" : "#ad2336")};
    }
    }
    Q_UNREACHABLE_RETURN({});
}

QString colorizeShell(QString css, const ShellColors &colors)
{
    const std::pair<const char *, QColor> replacements[] = {
        {"@background", colors.background}, {"@sidebar", colors.sidebar}, {"@surface", colors.surface},
        {"@line", colors.line}, {"@text", colors.text}, {"@muted", colors.muted}, {"@hover", colors.hover},
        {"@selected", colors.selected}, {"@accentText", colors.accentText}, {"@accent", colors.accent},
        {"@record", colors.record}
    };
    for (const auto &entry : replacements)
        css.replace(QLatin1String(entry.first), entry.second.name());
    return css;
}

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
        if (m_role == IconRole::Accent) {
            color = qApp->property(AccentColorProperty).value<QColor>();
            if (!color.isValid()) color = Qt::white;
        } else if (m_role == IconRole::Panel) {
            color = qApp->property(PanelColorProperty).value<QColor>();
        } else if (m_role == IconRole::PanelRecording) {
            color = qApp->property(PanelRecordingColorProperty).value<QColor>();
        } else if (m_role == IconRole::Recording) {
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

    if (!applyTheme(savedTheme, false) && !applyTheme(Type::System, false)) {
        // A missing resource must leave a usable native UI, never a path interpreted as QSS.
        m_application.setProperty(AccentColorProperty, {});
        m_application.setProperty(IconColorProperty, {});
        m_application.setProperty(RecordingColorProperty, {});
        m_application.setProperty(MenuColorProperty, {});
        m_application.setProperty(PanelColorProperty, {});
        m_application.setProperty(PanelRecordingColorProperty, {});
        m_application.setStyleSheet({});
    }
}

Theme::Type Theme::currentTheme() const
{
    return m_currentTheme;
}

bool Theme::applyTheme(Type theme)
{
    return applyTheme(theme, true);
}

bool Theme::applyTheme(Type theme, bool persist)
{
    const QString path = themePath(theme);
    const QString controls = loadStyleSheet(m_themeDirectory + "/Controls.qss");
    const QString styleSheet = loadStyleSheet(path);

    const bool collection = theme == Type::Nordic || theme == Type::Graphite
        || theme == Type::Ivory || theme == Type::Obsidian;
    static const auto collectionStyle = loadStyleSheet(QStringLiteral(":/src/theme/Collection.qss"));
    if (controls.isEmpty() || styleSheet.isEmpty() || (collection && collectionStyle.isEmpty()))
        return false;

    QColor iconColor;
    if (theme == Type::Dark)
        iconColor = QColor("#ffffff");
    else if (theme == Type::Classic || theme == Type::Cyberpunk)
        iconColor = QColor("#080a0f");
    const auto colors = shellColors(theme, m_application.palette());
    if (collection) iconColor = colors.text;
    m_application.setProperty(IconColorProperty, iconColor);
    m_application.setProperty(AccentColorProperty, collection ? colors.accentText : QColor(Qt::white));
    QColor recordingColor;
    if (theme == Type::Dark) recordingColor = QColor("#ff8585");
    else if (theme == Type::Classic) recordingColor = QColor("#cf0808");
    else if (theme == Type::Cyberpunk) recordingColor = QColor("#b80000");
    if (collection) recordingColor = colors.record;
    m_application.setProperty(RecordingColorProperty, recordingColor);
    m_application.setProperty(MenuColorProperty, colors.text);
    m_application.setProperty(PanelColorProperty, colors.text);
    m_application.setProperty(PanelRecordingColorProperty, colors.record);
    static const auto shell = loadStyleSheet(QStringLiteral(":/src/theme/MainWindow.qss"));
    const auto base = controls + '\n' + styleSheet + '\n';
    m_application.setStyleSheet(base + (collection ? colorizeShell(collectionStyle, colors) + '\n' : QString())
                               + colorizeShell(shell, colors));
    m_currentTheme = theme;

    if (persist)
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
    case Type::Nordic:
        return m_themeDirectory + '/' + QString::fromLatin1(NordicThemePath);
    case Type::Graphite:
        return m_themeDirectory + '/' + QString::fromLatin1(GraphiteThemePath);
    case Type::Ivory:
        return m_themeDirectory + '/' + QString::fromLatin1(IvoryThemePath);
    case Type::Obsidian:
        return m_themeDirectory + '/' + QString::fromLatin1(ObsidianThemePath);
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
    const auto path = QString::fromLatin1(SettingsFile);
    if (!ini_settings::canUpdate(path))
        return;
    QSettings settings(path, QSettings::IniFormat);

    // Force parsing before a write: preserve an unreadable user configuration.
    (void)settings.allKeys();
    if (settings.status() != QSettings::NoError)
        return;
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
    case Type::Nordic:
        return QStringLiteral("nordic");
    case Type::Graphite:
        return QStringLiteral("graphite");
    case Type::Ivory:
        return QStringLiteral("ivory");
    case Type::Obsidian:
        return QStringLiteral("obsidian");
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

    if (normalizedValue == QStringLiteral("nordic")) return Type::Nordic;
    if (normalizedValue == QStringLiteral("graphite")) return Type::Graphite;
    if (normalizedValue == QStringLiteral("ivory")) return Type::Ivory;
    if (normalizedValue == QStringLiteral("obsidian")) return Type::Obsidian;

    return Type::System;
}

QColor Theme::accentColor(Type theme) const
{
    return shellColors(theme, m_application.palette()).accent;
}

QColor Theme::playingRowColor() const
{
    switch (m_currentTheme) {
    case Type::System:
        return shellColors(Type::System, m_application.palette()).selected;

    case Type::Dark:
        return QColor("#343e68");

    case Type::Classic:
        return QColor("#d9ead3");

    case Type::Cyberpunk:
        return QColor("#323e62");
    case Type::Nordic:
    case Type::Graphite:
    case Type::Ivory:
    case Type::Obsidian:
        return shellColors(m_currentTheme, m_application.palette()).playing;
    }

    return QColor("#dff5ff");
}

QIcon Theme::monochromeIcon(const QString &path, const QColor &foreground)
{
    return QIcon(new MonochromeIconEngine(path, foreground));
}

QIcon Theme::accentIcon(const QString &path)
{
    return QIcon(new MonochromeIconEngine(path, {}, IconRole::Accent));
}

QIcon Theme::panelIcon(const QString &path)
{
    return QIcon(new MonochromeIconEngine(path, {}, IconRole::Panel));
}

QIcon Theme::panelRecordingIcon(const QString &path)
{
    return QIcon(new MonochromeIconEngine(path, {}, IconRole::PanelRecording));
}

QIcon Theme::recordingIcon(const QString &path)
{
    return QIcon(new MonochromeIconEngine(path, {}, IconRole::Recording));
}

QIcon Theme::menuIcon(const QString &path)
{
    return QIcon(new MonochromeIconEngine(path, {}, IconRole::Menu));
}
