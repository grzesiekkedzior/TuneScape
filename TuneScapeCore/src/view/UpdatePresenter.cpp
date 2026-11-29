#include "include/view/UpdatePresenter.h"
#include "include/WindowPresentation.h"
#include "ui_update_dialog.h"
#include <QAction>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QEvent>
#include <QMainWindow>
#include <QMenu>
#include <QStatusBar>

namespace {
QString label(const char *text) { return QCoreApplication::translate("UpdateDialog", text); }
}

UpdatePresenter::UpdatePresenter(QMainWindow &window, QMenu &menu, UpdateChecker &checker)
    : QObject(&window), m_window(window), m_checker(checker)
{
    menu.addSeparator();
    auto *check = menu.addAction(label("Check for updates..."));
    check->setObjectName("checkForUpdates");
    auto *automatic = menu.addAction(label("Automatically check for updates"));
    automatic->setObjectName("automaticUpdateChecks");
    automatic->setCheckable(true);
    automatic->setChecked(checker.automaticEnabled());
    connect(check, &QAction::triggered, this, [this] { m_checker.checkManually(); });
    connect(automatic, &QAction::triggered, this, [this, automatic](bool enabled) {
        if (!m_checker.setAutomaticEnabled(enabled))
            m_window.statusBar()->showMessage(label("Unable to save the update preference."), 5000);
        automatic->setChecked(m_checker.automaticEnabled());
        if (m_checker.automaticEnabled())
            return;
        if (m_pending && !m_pending->manual)
            m_pending.reset();
        if (m_shown && !m_shown->manual)
            m_dialog->reject();
    });
    connect(&checker, &UpdateChecker::completed, this, [this](const UpdateChecker::Result &result, bool manual) {
        if (!manual && (!m_checker.shouldNotify(result) || (m_pending && m_pending->manual)))
            return;
        m_pending = Notice{result, manual};
        present();
    });
    window.installEventFilter(this);
}

UpdatePresenter::~UpdatePresenter()
{
    delete m_dialog;
    delete m_ui;
}

bool UpdatePresenter::canPresent() const
{
    return m_window.isVisible() && !m_window.isMinimized();
}

bool UpdatePresenter::eventFilter(QObject *object, QEvent *event)
{
    if (object == &m_window && (event->type() == QEvent::Show || event->type() == QEvent::Hide
                               || event->type() == QEvent::WindowStateChange)) {
        // Inspect final visibility after Qt has completed the transition (Tray and MiniPlayer
        // use the same ordinary MainWindow hide/show path).
        QTimer::singleShot(0, this, [this] {
            if (!canPresent() && m_shown) {
                if (!m_pending)
                    m_pending = m_shown;
                m_shown.reset();
                m_dialog->hide();
            }
            present();
        });
    }
    return QObject::eventFilter(object, event);
}

void UpdatePresenter::createDialog()
{
    m_dialog = new QDialog(&m_window);
    m_ui = new Ui::UpdateDialog;
    m_ui->setupUi(m_dialog);
    m_dialog->setModal(false);
    connect(m_ui->later, &QPushButton::clicked, m_dialog, &QDialog::reject);
    connect(m_ui->skip, &QPushButton::clicked, this, [this] {
        if (!m_shown)
            return;
        if (m_checker.skipVersion(m_shown->result.version))
            m_dialog->accept();
        else {
            m_ui->feedback->setText(label("Unable to save the skipped version."));
            m_ui->feedback->show();
        }
    });
    connect(m_ui->download, &QPushButton::clicked, this, [this] {
        if (!QDesktopServices::openUrl(UpdateChecker::downloadUrl())) {
            m_ui->feedback->setText(label("Unable to open the download page."));
            m_ui->feedback->show();
        }
    });
    connect(m_ui->notes, &QPushButton::clicked, this, [this] {
        if (m_shown && !m_shown->result.releaseNotes.isEmpty()
            && !QDesktopServices::openUrl(m_shown->result.releaseNotes)) {
            m_ui->feedback->setText(label("Unable to open the release notes."));
            m_ui->feedback->show();
        }
    });
    connect(m_dialog, &QDialog::finished, this, [this] {
        m_shown.reset();
        QTimer::singleShot(0, this, &UpdatePresenter::present);
    });
}

void UpdatePresenter::present()
{
    if (!m_pending || !canPresent() || (m_shown && !m_pending->manual))
        return;
    auto pending = std::move(*m_pending);
    m_pending.reset();
    if (!pending.manual && !m_checker.shouldNotify(pending.result))
        return;
    if (!m_dialog)
        createDialog();
    m_shown = std::move(pending);
    const auto &notice = *m_shown;
    using Status = UpdateChecker::Status;
    const auto status = notice.result.status;
    const bool available = status == Status::Available;
    QString message;
    switch (status) {
    case Status::Available: message = label("A new version of TuneScape is available."); break;
    case Status::Current: message = label("You are using the latest version of TuneScape."); break;
    case Status::Ignored: message = label("No newer stable version of TuneScape was found."); break;
    case Status::RateLimited: message = label("Update service is temporarily unavailable. Please try again later."); break;
    case Status::InvalidResponse:
    case Status::Unavailable: message = label("Unable to check for updates. Please try again later."); break;
    }
    m_ui->message->setText(message);
    m_ui->installedVersion->setText(label("Installed version: %1").arg(m_checker.installedVersion()));
    m_ui->latestVersion->setText(label("Latest version: %1").arg(notice.result.version));
    m_ui->latestVersion->setVisible(available);
    m_ui->feedback->hide();
    m_ui->download->setVisible(available);
    m_ui->notes->setVisible(available);
    m_ui->skip->setVisible(available);
    m_ui->later->setText(available ? label("Later") : label("Close"));
    m_dialog->setAttribute(Qt::WA_ShowWithoutActivating, !notice.manual);
    m_dialog->adjustSize();
    m_dialog->show();
    WindowPresentation::keepOnScreen(m_dialog);
    if (notice.manual) {
        m_dialog->raise();
        m_dialog->activateWindow();
    }
}
