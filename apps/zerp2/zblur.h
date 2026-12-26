// WynlandOS - Zerp's blur: what is really behind a see-through window -- the
// wallpaper, the shell's desk, other windows and their shadows -- blurred on
// the GPU (dual Kawase). Zerp decides by itself: a window with alpha gets it,
// no program asks for anything.
//
// Two items, because a window's own shadow and border are drawn between:
//   Backdrop { id: b }        first in the tile: takes the picture drawn so
//                             far under it and blurs it; draws nothing
//   Frost { source: b }       under the window's surface: shows it, its
//                             corners cut
#pragma once
#include <QtQuick/QQuickItem>
#include <QtCore/QPointer>
#include <memory>

struct ZBlurPicture;   // the blurred picture, the render thread's (zblur.cpp)

class ZBackdrop : public QQuickItem
{
    Q_OBJECT
    Q_PROPERTY(int strength MEMBER m_strength NOTIFY changed)   // 1 weak .. 3 strong
public:
    ZBackdrop();
    std::shared_ptr<ZBlurPicture> picture() const { return m_picture; }

signals:
    void changed();

protected:
    QSGNode *updatePaintNode(QSGNode *old, UpdatePaintNodeData *) override;

private:
    std::shared_ptr<ZBlurPicture> m_picture;
    int m_strength = 2;
};

class ZFrost : public QQuickItem
{
    Q_OBJECT
    Q_PROPERTY(ZBackdrop *source READ source WRITE setSource NOTIFY changed)
    Q_PROPERTY(qreal radius MEMBER m_radius NOTIFY changed)
public:
    ZFrost();
    ZBackdrop *source() const { return m_source; }
    void setSource(ZBackdrop *b) { if (b != m_source) { m_source = b; emit changed(); } }

signals:
    void changed();

protected:
    QSGNode *updatePaintNode(QSGNode *old, UpdatePaintNodeData *) override;

private:
    QPointer<ZBackdrop> m_source;
    qreal m_radius = 0;
};
