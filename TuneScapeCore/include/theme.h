#ifndef THEME_H
#define THEME_H

#include <QApplication>
#include <QColor>
#include <QIcon>
#include <QObject>
#include <QString>

class Theme : public QObject
{
    Q_OBJECT

public:
    enum class Type { System, Dark, Classic, Cyberpunk, Nordic, Graphite, Ivory, Obsidian };
    Q_ENUM(Type)

    explicit Theme(QApplication &application, QObject *parent = nullptr,
                   QString themeDirectory = QStringLiteral(":/src/theme"));

    Type currentTheme() const;
    QColor playingRowColor() const;
    QColor accentColor(Type theme) const;
    // Preserve the original monochrome glyph, with contrast and scaling supplied at paint time.
    static QIcon monochromeIcon(const QString &path, const QColor &foreground = {});
    static QIcon panelIcon(const QString &path);
    static QIcon accentIcon(const QString &path);
    static QIcon panelRecordingIcon(const QString &path);
    static QIcon recordingIcon(const QString &path);
    static QIcon menuIcon(const QString &path);

public slots:
    bool applyTheme(Type theme);

signals:
    void themeChanged(Theme::Type theme);

private:
    bool applyTheme(Type theme, bool persist);
    QString themePath(Type theme) const;
    QString loadStyleSheet(const QString &path) const;

    Type loadSavedTheme() const;
    void saveTheme(Type theme) const;

    static QString themeToString(Type theme);
    static Type themeFromString(const QString &value);

    QApplication &m_application;
    QString m_themeDirectory;
    Type m_currentTheme = Type::System;

    static constexpr auto SettingsFile = "application.properties";
    static constexpr auto ThemeProperty = "theme";

    static constexpr auto DarkThemePath = "Combinear.qss";
    static constexpr auto SystemThemePath = "LightTheme.qss";
    static constexpr auto ClassicThemePath = "Light.qss";

    static constexpr auto CyberpunkThemePath = "Cyberpunk.qss";
    static constexpr auto NordicThemePath = "Nordic.qss";
    static constexpr auto GraphiteThemePath = "Graphite.qss";
    static constexpr auto IvoryThemePath = "Ivory.qss";
    static constexpr auto ObsidianThemePath = "Obsidian.qss";
};

#endif // THEME_H
