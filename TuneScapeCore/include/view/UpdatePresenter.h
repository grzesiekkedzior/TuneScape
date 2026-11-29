#ifndef UPDATEPRESENTER_H
#define UPDATEPRESENTER_H

#include "include/UpdateChecker.h"
#include <optional>

class QDialog;
class QMainWindow;
class QMenu;
namespace Ui { class UpdateDialog; }

class UpdatePresenter final : public QObject
{
public:
    UpdatePresenter(QMainWindow &window, QMenu &menu, UpdateChecker &checker);
    ~UpdatePresenter() override;

protected:
    bool eventFilter(QObject *object, QEvent *event) override;

private:
    struct Notice { UpdateChecker::Result result; bool manual; };
    bool canPresent() const;
    void present();
    void createDialog();

    QMainWindow &m_window;
    UpdateChecker &m_checker;
    QDialog *m_dialog = nullptr;
    Ui::UpdateDialog *m_ui = nullptr;
    std::optional<Notice> m_pending;
    std::optional<Notice> m_shown;
};

#endif
