// WynlandOS - Zerp 2.0: the clipboard filled by Zerp itself (see zclip.h)
#include "zclip.h"

#include <QtCore/QByteArray>
#include <QtCore/QMimeData>
#include <QtCore/QString>
#include <QtWaylandCompositor/QWaylandCompositor>
#include <QtWaylandCompositor/QWaylandSeat>
#include <QtWaylandCompositor/QWaylandSurface>
#include <private/qwaylandcompositor_p.h>
#include <private/qwaylandseat_p.h>
#include <private/qwldatadevice_p.h>
#include <private/qwldatadevicemanager_p.h>
#include <private/wayland-wayland-server-protocol.h>

#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <thread>
#include <unistd.h>

namespace {

QByteArray s_mime, s_data;

// DataDeviceManager::m_compositorOwnsSelection: true from overrideSelection()
// until a client sets a selection. Private, and no accessor; the standard lets
// an explicit instantiation name it.
bool QtWayland::DataDeviceManager::*ownsMember();
template <bool QtWayland::DataDeviceManager::*M> struct Open {
    friend bool QtWayland::DataDeviceManager::*ownsMember() { return M; }
};
template struct Open<&QtWayland::DataDeviceManager::m_compositorOwnsSelection>;

bool ours(QWaylandCompositor *c)
{
    QtWayland::DataDeviceManager *m = QWaylandCompositorPrivate::get(c)->dataDeviceManager();
    return m && m->*ownsMember();
}

void writeOut(QByteArray data, int fd)
{
    sigset_t s;   // a client that closes its end early
    sigemptyset(&s);
    sigaddset(&s, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &s, nullptr);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    const char *p = data.constData();
    qsizetype left = data.size();
    while (left > 0) {
        const ssize_t n = write(fd, p, size_t(left));
        if (n > 0) { p += n; left -= n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno != EAGAIN) break;
        pollfd pf = { fd, POLLOUT, 0 };
        if (poll(&pf, 1, 10000) <= 0) break;   // a client that does not read
    }
    close(fd);
}

void offerAccept(wl_client *, wl_resource *, uint32_t, const char *) {}
void offerReceive(wl_client *, wl_resource *, const char *mime, int32_t fd)
{
    if (s_mime != mime) { close(fd); return; }
    std::thread(writeOut, s_data, fd).detach();
}
void offerDestroy(wl_client *, wl_resource *r) { wl_resource_destroy(r); }
void offerFinish(wl_client *, wl_resource *) {}
void offerActions(wl_client *, wl_resource *, uint32_t, uint32_t) {}
const struct wl_data_offer_interface s_offer = { offerAccept, offerReceive, offerDestroy, offerFinish, offerActions };

wl_iterator_result offerTo(wl_resource *device, void *)
{
    if (std::strcmp(wl_resource_get_class(device), "wl_data_device")) return WL_ITERATOR_CONTINUE;
    wl_resource *o = wl_resource_create(wl_resource_get_client(device), &::wl_data_offer_interface,
                                        wl_resource_get_version(device), 0);
    if (!o) return WL_ITERATOR_STOP;
    wl_resource_set_implementation(o, &s_offer, nullptr, nullptr);
    wl_data_device_send_data_offer(device, o);
    wl_data_offer_send_offer(o, s_mime.constData());
    wl_data_device_send_selection(device, o);
    return WL_ITERATOR_CONTINUE;
}

void offer(QWaylandSurface *surface)
{
    if (surface && surface->waylandClient()) wl_client_for_each_resource(surface->waylandClient(), offerTo, nullptr);
}

} // namespace

bool zerpCopy(QWaylandCompositor *c, const QString &mime, const QByteArray &data)
{
    QWaylandSeat *seat = c ? c->defaultSeat() : nullptr;
    if (!seat || data.isEmpty()) return false;
    s_mime = mime.toLatin1();
    s_data = data;

    static bool listening = false;
    if (!listening) {
        listening = true;
        QObject::connect(seat, &QWaylandSeat::keyboardFocusChanged, c, [c](QWaylandSurface *now) {
            if (ours(c)) offer(now);
        });
    }

    // the previous owner told it lost the clipboard, and ownership marked:
    // Qt's part. Not with a focused client that has no data device (it
    // crashes): the focus is put aside for the moment.
    QWaylandSurface *focus = seat->keyboardFocus();
    const QtWayland::DataDevice *dd = QWaylandSeatPrivate::get(seat)->dataDevice();
    const bool aside = focus && !(dd && dd->resourceMap().contains(focus->waylandClient()));
    if (aside) seat->setKeyboardFocus(nullptr);
    QMimeData mark;
    mark.setData(mime, QByteArrayLiteral(" "));
    c->overrideSelection(&mark);
    if (aside) seat->setKeyboardFocus(focus);
    else offer(focus);
    return true;
}
