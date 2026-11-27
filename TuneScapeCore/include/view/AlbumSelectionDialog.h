#ifndef ALBUMSELECTIONDIALOG_H
#define ALBUMSELECTIONDIALOG_H
#include "include/music_data/services/ResolverService.h"
#include "include/IconLoader.h"
#include <QDialog>
#include <QHash>
#include <QIcon>
class QLabel;
class QPushButton;
class QTableWidget;
class AlbumSelectionDialog : public QDialog
{
    Q_OBJECT
public:
    AlbumSelectionDialog(music_data::ResolverService *resolver,IconLoader *images,const music_data::Track &track,QWidget *parent=nullptr);
    ~AlbumSelectionDialog() override;
    void updateCandidates(const music_data::Track &track);
protected:
    void showEvent(QShowEvent *event) override;
private:
    QString currentId() const;
    void preview();
    void apply(bool automatic);
    QPointer<music_data::ResolverService> m_resolver;
    QPointer<IconLoader> m_images;
    quint64 m_token;
    QList<music_data::AlbumCandidate> m_candidates;
    QTableWidget *m_table;
    QLabel *m_status;
    QPushButton *m_select, *m_auto;
    bool m_busy=false, m_applying=false, m_initialized=false;
    IconLoader::RequestId m_imageRequest=0;
    QString m_previewId;
    QHash<QString,QIcon> m_icons;
};
#endif
