// WynlandOS - Zerp 2.0: a file's contents on the clipboard (hyprctl dispatch zcopy).
//
// Qt's own QWaylandCompositor::overrideSelection() is not enough:
//  - it offers the data to the client focused at that moment and to no one
//    later (QtWayland::DataDevice::setFocus knows only clients' selections);
//  - it crashes when that client never asked for a data device;
//  - the data is written into the client's pipe by the compositor's own
//    thread, blocking: a client slow to read would freeze the screen.
// So Zerp offers it itself, to each client as it gets the keyboard, until
// a client copies something of its own; a thread of its own does the writing.
#pragma once

class QByteArray;
class QString;
class QWaylandCompositor;

bool zerpCopy(QWaylandCompositor *compositor, const QString &mime, const QByteArray &data);
