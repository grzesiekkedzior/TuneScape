#include "include/view/AlbumSelectionDialog.h"
#include <QDialogButtonBox>
#include <QHeaderView>
#include <QLabel>
#include <QPushButton>
#include <QTableWidget>
#include <QVBoxLayout>
#include <QStyledItemDelegate>
#include <QStyle>
#include <algorithm>
#include <cmath>

namespace {
QColor readableSelectionText(const QColor &background)
{
    const auto linear=[](double channel){return channel<=0.04045?channel/12.92:std::pow((channel+0.055)/1.055,2.4);};
    const auto luminance=0.2126*linear(background.redF())+0.7152*linear(background.greenF())+0.0722*linear(background.blueF());
    return QColor(luminance>0.179?Qt::black:Qt::white);
}
class AlbumRowDelegate : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;
    void paint(QPainter *painter,const QStyleOptionViewItem &option,const QModelIndex &index) const override
    {
        auto row=option;
        // Keep keyboard navigation, without a separate focus/button frame inside one cell.
        row.state&=~QStyle::State_HasFocus;
        QStyledItemDelegate::paint(painter,row,index);
    }
};
}

AlbumSelectionDialog::AlbumSelectionDialog(music_data::ResolverService *resolver,IconLoader *images,const music_data::Track &track,QWidget *parent)
    : QDialog(parent),m_resolver(resolver),m_images(images),m_token(resolver->token())
{
    setObjectName("albumSelectionDialog");setWindowTitle(tr("Wybierz album"));setAttribute(Qt::WA_DeleteOnClose);
    resize(720,360);setMinimumSize(420,240);
    auto *layout=new QVBoxLayout(this);
    auto *hint=new QLabel(tr("Choose an album associated with the matching recordings. This does not identify the broadcast edition."),this);
    hint->setWordWrap(true);layout->addWidget(hint);
    m_table=new QTableWidget(0,6,this);m_table->setObjectName("albumCandidates");
    m_table->setHorizontalHeaderLabels({tr("Album"),tr("Artist"),tr("Year"),tr("Type"),tr("Recording version"),tr("Artwork")});
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);m_table->verticalHeader()->hide();
    m_table->setItemDelegate(new AlbumRowDelegate(m_table));
    m_table->ensurePolished();
    const auto highlight=m_table->palette().color(QPalette::Highlight);
    const auto selectedText=readableSelectionText(highlight);
    // Resolve the current theme first: palette(highlight) inside a local QSS rule
    // can otherwise use the application palette and replace a theme's row colors.
    m_table->setStyleSheet(QString("QTableWidget#albumCandidates {selection-background-color:%1;selection-color:%2;}"
        "QTableWidget#albumCandidates::item:selected, QTableWidget#albumCandidates::item:selected:hover {"
        "background-color:%1;color:%2;border:none;}").arg(highlight.name(),selectedText.name()));
    m_table->setWordWrap(false);m_table->setTextElideMode(Qt::ElideRight);
    m_table->setIconSize({48,48});m_table->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    m_table->setColumnWidth(1,100);m_table->setColumnWidth(2,44);m_table->setColumnWidth(3,76);
    m_table->setColumnWidth(4,110);m_table->setColumnWidth(5,98);
    m_table->verticalHeader()->setDefaultSectionSize(56);
    m_table->horizontalHeader()->setSectionResizeMode(0,QHeaderView::Stretch);layout->addWidget(m_table);
    m_status=new QLabel(this);m_status->setTextFormat(Qt::PlainText);m_status->setObjectName("albumSelectionStatus");m_status->setWordWrap(true);layout->addWidget(m_status);
    auto *buttons=new QDialogButtonBox(QDialogButtonBox::Cancel,this);
    m_select=buttons->addButton(tr("Select album"),QDialogButtonBox::AcceptRole);m_select->setObjectName("selectAlbum");
    m_auto=buttons->addButton(tr("Automatic matching"),QDialogButtonBox::ResetRole);m_auto->setObjectName("automaticAlbum");
    layout->addWidget(buttons);
    connect(buttons,&QDialogButtonBox::rejected,this,&QDialog::reject);
    connect(m_select,&QPushButton::clicked,this,[this]{apply(false);});
    connect(m_auto,&QPushButton::clicked,this,[this]{apply(true);});
    connect(m_table,&QTableWidget::currentCellChanged,this,[this]{m_select->setEnabled(!currentId().isEmpty());preview();});
    connect(resolver,&music_data::ResolverService::cleared,this,[this]{if(!m_applying)reject();});
    connect(resolver,&QObject::destroyed,this,&QDialog::reject);
    updateCandidates(track);
}
AlbumSelectionDialog::~AlbumSelectionDialog(){if(m_images)m_images->cancel(m_imageRequest);}
QString AlbumSelectionDialog::currentId() const
{
    const auto row=m_table->currentRow();return row>=0&&row<m_candidates.size()?m_candidates[row].id:QString();
}
void AlbumSelectionDialog::updateCandidates(const music_data::Track &track)
{
    m_auto->setEnabled(track.savedAlbumChoice);
    if(m_initialized&&m_candidates==track.albumCandidates){
        if(!m_busy&&!m_imageRequest)m_status->setText(track.candidatesLoading?tr("Loading compatible albums..."):m_candidates.isEmpty()?tr("No credible album candidates."):tr("Choose an album or return to automatic matching."));
        return;
    }
    m_initialized=true;
    const auto selected=currentId();m_candidates=track.albumCandidates;m_auto->setEnabled(track.savedAlbumChoice);
    for(auto it=m_icons.begin();it!=m_icons.end();){
        const bool present=std::any_of(m_candidates.cbegin(),m_candidates.cend(),[&](const auto &a){return a.id==it.key();});
        if(present)++it;else it=m_icons.erase(it);
    }
    m_table->blockSignals(true);m_table->setRowCount(m_candidates.size());int restore=selected.isEmpty()?0:-1;
    for(int row=0;row<m_candidates.size();++row){
        const auto &a=m_candidates[row];if(a.id==selected)restore=row;
        const QStringList text={a.title,a.artist,a.year,a.type,a.version,tr("Select to preview")};
        for(int column=0;column<text.size();++column){auto *item=new QTableWidgetItem(text[column].isEmpty()?QString::fromUtf8("\xe2\x80\x94"):text[column]);
            item->setFlags(Qt::ItemIsEnabled|Qt::ItemIsSelectable);
            item->setToolTip("<qt>"+text[column].toHtmlEscaped()+"</qt>");m_table->setItem(row,column,item);}
        if(m_icons.contains(a.id)){m_table->item(row,0)->setIcon(m_icons[a.id]);m_table->item(row,5)->setText(tr("Available"));}
    }
    if(!m_candidates.isEmpty()&&restore>=0)m_table->setCurrentCell(restore,0);
    else{m_table->setCurrentCell(-1,-1);m_table->clearSelection();}
    m_table->blockSignals(false);m_select->setEnabled(!currentId().isEmpty());
    m_status->setText(track.candidatesLoading?tr("Loading compatible albums..."):m_candidates.isEmpty()?tr("No credible album candidates."):tr("Select a row to load its artwork. No edition is selected automatically."));
    if(restore<0&&!m_candidates.isEmpty())m_status->setText(tr("The candidate list changed. Select an album again."));
    preview();
}
void AlbumSelectionDialog::showEvent(QShowEvent *event){QDialog::showEvent(event);preview();}
void AlbumSelectionDialog::preview()
{
    if(!isVisible()||!m_resolver||m_resolver->token()!=m_token)return;
    const auto id=currentId();
    if(m_imageRequest&&m_previewId==id)return;
    if(m_images)m_images->cancel(m_imageRequest);
    m_imageRequest=0;
    if(id.isEmpty()||m_busy||m_icons.contains(id))return;
    m_previewId=id;
    m_busy=true;m_status->setText(tr("Loading artwork for the selected album..."));
    m_resolver->previewAlbum(id,m_token,this,[this,id](QUrl url,QString error){
        m_busy=false;if(!isVisible())return;
        if(currentId()!=id){preview();return;}
        if(url.isEmpty()||!m_images){m_status->setText(error.isEmpty()?tr("No cover is available for this album."):tr("Artwork service unavailable: %1").arg(error));return;}
        m_imageRequest=m_images->request(url,{64,64},devicePixelRatioF(),this,[this,id](auto request,const QPixmap &image){
            if(request!=m_imageRequest||id!=currentId()||!isVisible())return;
            m_imageRequest=0;
            if(image.isNull()){m_status->setText(tr("The cover image could not be downloaded or decoded."));return;}
            m_icons[id]=QIcon(image);m_table->item(m_table->currentRow(),0)->setIcon(m_icons[id]);
            m_table->item(m_table->currentRow(),5)->setText(tr("Available"));m_status->setText(tr("Artwork loaded. Choose Select album to apply."));
        });
    });
}
void AlbumSelectionDialog::apply(bool automatic)
{
    if(!m_resolver||m_resolver->token()!=m_token){reject();return;}
    m_applying=true;
    const auto error=automatic?m_resolver->useAutomaticAlbum(m_token):m_resolver->chooseAlbum(currentId(),m_token);
    m_applying=false;if(!error.isEmpty()){m_status->setText(error);return;}accept();
}
