// WynlandOS - Zerp 2.0: the pointer's hover for Wayland clients.
//
// Qt Quick in Zerp delivers no hover: a mouse move with no button pressed
// reached no QWaylandQuickItem (not the windows, not the shell's layer
// surfaces -- through QCoreApplication::sendEvent and through
// QWindowSystemInterface alike), so a client heard of the pointer only on
// a click: buttons in Chromium and Firefox lit up late, menus did not
// follow the mouse, tooltips never came.
//
// So Zerp routes it itself: on each move with no button down, the topmost
// Wayland item under the pointer whose surface takes input there gets
// wl_pointer.enter/motion (QWaylandSeat::sendMouseMoveEvent); with none
// there (the wallpaper, Zerp's own frame), the client the pointer was over
// gets wl_pointer.leave. Presses and drags stay Qt's (they worked).
#pragma once

class QQuickWindow;
class QPointF;

void zerpHover(QQuickWindow *window, const QPointF &scenePos);

