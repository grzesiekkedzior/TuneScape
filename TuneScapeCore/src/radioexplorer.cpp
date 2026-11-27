#include "include/radioexplorer.h"
#include "include/theme.h"

RadioExplorer::RadioExplorer(QWidget *parent)
    : QObject(parent)
{}

RadioExplorer::RadioExplorer(Ui::MainWindow *ui)
    : ui(ui)
{
    itemModel = new QStandardItemModel(this);
    library = new QStandardItem(LIBRARY);
    top = new QStandardItem(Theme::panelIcon(":/images/img/top.png"), TOP);
    popular = new QStandardItem(Theme::panelIcon(":/images/img/popular.png"), POPULAR);
    newRadios = new QStandardItem(Theme::panelIcon(":/images/img/new.png"), NEW);
    favorite = new QStandardItem(Theme::panelIcon(":/images/img/favourite.png"), FAVORITE);
}

void RadioExplorer::setNotEditableTree()
{
    library->setEditable(false);
    top->setEditable(false);
    popular->setEditable(false);
    newRadios->setEditable(false);
    favorite->setEditable(false);
}

void RadioExplorer::createTree()
{
    itemModel->appendRow(library);
    library->appendRow(top);
    library->appendRow(popular);
    library->appendRow(newRadios);
    library->appendRow(favorite);
}

void RadioExplorer::setBoldFont()
{
    QFont boldFont;
    boldFont.setBold(true);
    library->setData(boldFont, Qt::FontRole);
}

void RadioExplorer::setModelView()
{
    ui->treeView->setModel(itemModel);
    ui->treeView->setRootIndex(library->index());
}

void RadioExplorer::createMenu()
{
    setNotEditableTree();
    setBoldFont();
    createTree();
    setModelView();
}
