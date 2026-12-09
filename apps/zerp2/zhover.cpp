// WynlandOS - Zerp 2.0: the pointer's hover for Wayland clients (zhover.h).
#include "zhover.h"

#include <QtQuick/QQuickItem>
#include <QtQuick/QQuickWindow>
#include <QtWaylandCompositor/QWaylandCompositor>
#include <QtWaylandCompositor/QWaylandPointer>
#include <QtWaylandCompositor/QWaylandQuickItem>
#include <QtWaylandCompositor/QWaylandSeat>
#include <QtWaylandCompositor/QWaylandSurface>
#include <QtWaylandCompositor/QWaylandView>

// The pointer's leave, when it goes off every client: Qt sends it only from
// QWaylandPointerPrivate::ensureEntered() (exported, but a private member;
// QWaylandSeat::setMouseFocus(nullptr) alone left the client "entered" --
// its last hovered button stayed lit). Opened up for this file alone.
#define private public
#include <QtWaylandCompositor/private/qwaylandpointer_p.h>
#undef private

#include <algorithm>

namespace {

// The item hover reaches: the topmost Wayland item under p whose surface
// takes input there (its input region: a shell's full-screen layer with a
// small region lets it through). `stop`: an item of Zerp's own that takes
// hover covers p (the lock screen's cover) -- no client gets it then.
QWaylandQuickItem *under(QQuickItem *it, const QPointF &p, bool &stop)
{
    QList<QQuickItem *> kids = it->childItems();
    // paint order: by z, then as listed; the last painted is on top
    std::stable_sort(kids.begin(), kids.end(), [](QQuickItem *a, QQuickItem *b) { return a->z() < b->z(); });
    for (qsizetype i = kids.size() - 1; i >= 0; i--) {
        QQuickItem *k = kids[i];
        if (!k->isVisible() || !k->isEnabled() || k->opacity() <= 0) continue;
        const QPointF lp = k->mapFromScene(p);
        const bool in = k->contains(lp);
        if (k->clip() && !in) continue;
        // (its children are painted over it)
        if (QWaylandQuickItem *w = under(k, p, stop)) return w;
        if (stop || !in) { if (stop) return nullptr; continue; }
        if (auto *w = qobject_cast<QWaylandQuickItem *>(k)) {
            QWaylandSurface *s = w->surface();
            if (s && !s->isCursorSurface() && w->view() && w->inputEventsEnabled() && w->inputRegionContains(lp))
                return w;
            continue;
        }
        if (k->acceptHoverEvents()) { stop = true; return nullptr; }
    }
    return nullptr;
}

} // namespace

void zerpHover(QQuickWindow *window, const QPointF &p)
{
    static QWaylandCompositor *wc = nullptr;
    if (!wc) wc = window->findChild<QWaylandCompositor *>();
    if (!wc) return;
    QWaylandSeat *seat = wc->defaultSeat();
    QWaylandPointer *ptr = seat ? seat->pointer() : nullptr;
    if (!ptr) return;
    bool stop = false;
    if (QWaylandQuickItem *w = under(window->contentItem(), p, stop)) {
        seat->sendMouseMoveEvent(w->view(), w->mapToSurface(w->mapFromScene(p)), p);
        return;
    }
    // off every client: it hears that the pointer left
    auto *d = static_cast<QWaylandPointerPrivate *>(QObjectPrivate::get(ptr));
    if (d->enteredSurface || seat->mouseFocus()) {
        seat->setMouseFocus(nullptr);
        d->ensureEntered(nullptr);
    }
}

