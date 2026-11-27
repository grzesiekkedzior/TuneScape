#include "include/customcolordelegate.h"
#include "include/model/RadioStationsModel.h"

#include <QPainter>
#include <QPainterPath>

CustomColorDelegate::CustomColorDelegate(int target, const QColor &color, QObject *parent)
    : QStyledItemDelegate(parent)
    , targetRow(target)
    , rowColor(color)
{}

void CustomColorDelegate::paint(QPainter *painter,
                                const QStyleOptionViewItem &option,
                                const QModelIndex &index) const
{
    QStyleOptionViewItem opt(option);
    initStyleOption(&opt, index);

    if (opt.widget && opt.widget->property("stationCards").toBool()) {
        const bool playing = index.row() == targetRow;
        const bool selected = opt.state.testFlag(QStyle::State_Selected);
        const bool hovered = opt.state.testFlag(QStyle::State_MouseOver);
        const bool first = index.column() == static_cast<int>(Column::StationColumn);
        const bool last = index.column() == static_cast<int>(Column::BitrateColumn);
        const auto rect = opt.rect.adjusted(0, 2, 0, -2);
        const QColor ink = opt.palette.color(selected && !playing ? QPalette::HighlightedText : QPalette::Text);
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing);
        painter->setClipRect(opt.rect);
        if (playing || selected || hovered) {
            QPainterPath row;
            row.addRoundedRect(QRectF(rect.adjusted(first ? 0 : -8, 0, last ? 0 : 8, 0)), 7, 7);
            painter->fillPath(row, playing ? rowColor
                                  : opt.palette.color(selected ? QPalette::Highlight : QPalette::AlternateBase));
        } else {
            auto line = ink;
            line.setAlpha(40);
            painter->setPen(line);
            painter->drawLine(opt.rect.bottomLeft(), opt.rect.bottomRight() + QPoint(1, 0));
        }
        painter->setPen(ink);
        auto textRect = rect.adjusted(12, 0, -9, 0);
        if (first) {
            const int edge = opt.decorationSize.width();
            const QRect image(textRect.left(), rect.center().y() - edge / 2, edge, edge);
            painter->save();
            QPainterPath clip;
            clip.addRoundedRect(QRectF(image), 7, 7);
            painter->setClipPath(clip, Qt::IntersectClip);
            opt.icon.paint(painter, image);
            painter->restore();
            textRect.setLeft(image.right() + 13);
            const auto host = index.siblingAtColumn(static_cast<int>(Column::HomepageColumn)).data().toString();
            auto titleFont = opt.font;
            titleFont.setWeight(QFont::DemiBold);
            painter->setFont(titleFont);
            const QFontMetrics titleMetrics(titleFont);
            if (!host.isEmpty())
                textRect.adjust(0, -10, 0, -10);
            painter->drawText(textRect, Qt::AlignVCenter | Qt::AlignLeft,
                              titleMetrics.elidedText(opt.text, Qt::ElideRight, textRect.width()));
            if (!host.isEmpty()) {
                painter->setFont(opt.font);
                painter->setOpacity(0.72);
                painter->drawText(textRect.translated(0, 20), Qt::AlignVCenter | Qt::AlignLeft,
                                  opt.fontMetrics.elidedText(host, Qt::ElideRight, textRect.width()));
            }
        } else {
            painter->setFont(opt.font);
            painter->drawText(textRect, Qt::AlignVCenter | Qt::AlignLeft,
                              opt.fontMetrics.elidedText(opt.text, Qt::ElideRight, textRect.width()));
        }
        painter->restore();
        return;
    }

    if (targetRow != -1 && index.row() == targetRow) {
        painter->save();
        painter->fillRect(opt.rect, rowColor);
        painter->restore();

        const QColor textColor = rowColor.lightnessF() < 0.5 ? Qt::white : Qt::black;

        opt.palette.setColor(QPalette::Text, textColor);
        opt.palette.setColor(QPalette::WindowText, textColor);

        opt.state &= ~QStyle::State_Selected;
        opt.backgroundBrush = Qt::NoBrush;
    }

    QStyledItemDelegate::paint(painter, opt, index);
}

void CustomColorDelegate::setPlayingRow(int row, const QColor &color)
{
    targetRow = row;
    rowColor = color;
}

int CustomColorDelegate::playingRow() const
{
    return targetRow;
}
