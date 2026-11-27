#include "include/controller/PlayerUIController.h"
#include "include/controller/PlaybackController.h"
#include <QIcon>
#include "include/miniplayer.h"
#include "include/theme.h"
#include "ui_mainwindow.h"

namespace {
constexpr auto RadioIconPath = ":/images/img/radio96x96.png";
constexpr auto PlayIconPath = ":/images/img/play30.png";
constexpr auto PauseIconPath = ":/images/img/pause30.png";
constexpr auto FavoriteIconPath = ":/images/img/bookmark-file.png";
constexpr auto EmptyFavoriteIconPath = ":/images/img/bookmark-empty.png";

void setLabelImage(QLabel *label, const QPixmap &pixmap)
{
    const auto bounds = label->contentsRect().size() - QSize(2 * label->margin(), 2 * label->margin());
    auto image = pixmap;
    const auto logical = pixmap.deviceIndependentSize();
    if (!pixmap.isNull() && bounds.isValid() && (logical.width() > bounds.width() || logical.height() > bounds.height()))
        image = pixmap.scaled(bounds * pixmap.devicePixelRatioF(), Qt::KeepAspectRatio, Qt::SmoothTransformation);
    label->setScaledContents(false);
    label->setPixmap(image);
}
} // namespace

void PlayerUIController::updatePlaybackControls(bool canPause)
{
    Q_ASSERT(m_ui);
    Q_ASSERT(m_miniPlayer);

    const QIcon icon = Theme::monochromeIcon(canPause ? PauseIconPath : PlayIconPath);
    const auto action = canPause ? tr("Pause") : tr("Play");

    m_ui->playPause->setIcon(Theme::monochromeIcon(canPause ? PauseIconPath : PlayIconPath, Qt::white));
    m_miniPlayer->getMui()->play->setIcon(icon);
    m_ui->playPause->setToolTip(action);
    m_miniPlayer->getMui()->play->setToolTip(action);
}

void PlayerUIController::setDefaultImage()
{
    const QPixmap image(RadioIconPath);
    for (auto *label : {m_ui->infoLabel, m_ui->radioIcon, m_miniPlayer->getMui()->radioImage})
        setLabelImage(label, image);
}

void PlayerUIController::setStationImage(const QPixmap &pixmap)
{
    Q_ASSERT(m_ui);
    Q_ASSERT(m_miniPlayer);

    for (auto *label : {m_ui->infoLabel, m_ui->radioIcon, m_miniPlayer->getMui()->radioImage})
        setLabelImage(label, pixmap);

}

void PlayerUIController::setMetadata(const QString &metadata)
{
    Q_ASSERT(m_ui);
    Q_ASSERT(m_miniPlayer);

    m_ui->infoData->setTextFormat(Qt::PlainText);
    m_miniPlayer->getMui()->radioText->setTextFormat(Qt::PlainText);
    m_ui->infoData->setText(metadata);
    m_miniPlayer->getMui()->radioText->setText(metadata);
}

void PlayerUIController::clearMetadata()
{
    Q_ASSERT(m_ui);
    Q_ASSERT(m_miniPlayer);

    m_ui->infoData->clear();
    m_miniPlayer->getMui()->radioText->clear();
}

void PlayerUIController::setFavorite(bool isFavorite)
{
    Q_ASSERT(m_ui);

    const QIcon icon = Theme::panelIcon(isFavorite ? FavoriteIconPath : EmptyFavoriteIconPath);
    m_ui->favorite->setIcon(icon);
}

void PlayerUIController::setVolumeIcon(int volume)
{
    Q_ASSERT(m_ui);

    const QIcon icon = Theme::panelIcon(volume == 0 ? ":/images/img/audiostop.png" : ":/images/img/audioplay.png");

    m_ui->volume->setIcon(icon);
    m_ui->volumePercent->setText(tr("%1%").arg(volume));
}

void PlayerUIController::initialize(Ui::MainWindow *ui, miniplayer *miniPlayer, PlaybackController &playback)
{
    Q_ASSERT(ui);
    Q_ASSERT(miniPlayer);

    m_ui = ui;
    m_miniPlayer = miniPlayer;
    connect(&playback, &PlaybackController::stateChanged, this, [this, &playback] {
        updatePlaybackControls(playback.canPause());
    });
    updatePlaybackControls(playback.canPause());
}
