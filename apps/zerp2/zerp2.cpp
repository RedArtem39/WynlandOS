// WynlandOS - Zerp 2.0 client hosting, see zerp2.h.
#include "zerp2.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QPointer>
#include <QtCore/QTimer>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QSaveFile>
#include <QtCore/QDateTime>
#include <QtGui/QImage>
#include <QtGui/QKeyEvent>
#include <QtGui/QScreen>
#include <QtGui/QWheelEvent>
#include <QtQuick/QQuickWindow>
#include <QtQuick/QSGSimpleTextureNode>
#include <QtQuick/QSGTexture>
#include <QtWaylandCompositor/QWaylandClient>
#include <QtWaylandCompositor/QWaylandCompositor>
#include <QtWaylandCompositor/QWaylandKeymap>
#include <QtWaylandCompositor/QWaylandSeat>
#include <QtWaylandCompositor/QWaylandSurface>
#include <QtWaylandCompositor/QWaylandBufferRef>
#include <QtWaylandCompositor/QWaylandView>
#include <QtWaylandCompositor/QWaylandXdgSurface>
#include <QtWaylandCompositor/QWaylandXdgToplevel>
#include <rhi/qrhi.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

// WynlandOS syscalls (kernel/syscall.c)
static long sys_shm_create(long size) { return syscall(407, size, 0, 0); }
// a client gets the session's environment (HOME, USER, ... of who logged in)
extern char **environ;
// The programs started here are collected once they end, each by its own pid
// (never waitpid(-1): QProcess waits for its programs itself, and the lock
// screen's password check is one)
static long sys_spawn_argv(const char *path, const char **argv)
{
    static QList<pid_t> kids;
    static QTimer *reaper = nullptr;
    const long pid = syscall(408, path, argv, environ);
    if (pid <= 0) return pid;
    kids.append((pid_t)pid);
    if (!reaper) {
        reaper = new QTimer(qApp);
        QObject::connect(reaper, &QTimer::timeout, reaper, [] {
            for (int i = kids.size() - 1; i >= 0; i--)
                if (::waitpid(kids[i], nullptr, WNOHANG) != 0) kids.removeAt(i);
            if (kids.isEmpty()) reaper->stop();
        });
    }
    if (!reaper->isActive()) reaper->start(3000);
    return pid;
}
static long sys_process_alive(long pid) { return syscall(411, pid, 0, 0); }

static const int kOutboxMax = 128;

// ---------------------------------------------------------------- ZClient

ZClient::ZClient(int id, const QString &path, QObject *parent)
    : QObject(parent), m_id(id), m_path(path)
{
    const QString base = QFileInfo(path).completeBaseName();
    m_appId = base;
    if (base == QLatin1String("zerp_term") || base == QLatin1String("term")) m_title = QStringLiteral("Terminal");
    else if (base == QLatin1String("zerp_files") || base == QLatin1String("files")) m_title = QStringLiteral("Files");
    else if (base == QLatin1String("zerp_rofi")) m_title = QStringLiteral("Launcher");
    else if (base == QLatin1String("qmldemo")) m_title = QStringLiteral("Qt Quick demo");
    else if (base == QLatin1String("web")) m_title = QStringLiteral("Web");
    else m_title = base;
}

// A Wayland toplevel: no process of ours, no pipes; the surface is the
// client. It goes when the surface does.
ZClient::ZClient(int id, QObject *xdgSurface, QObject *parent)
    : QObject(parent), m_id(id), m_wayland(true), m_xdg(xdgSurface)
{
    auto *xdg = qobject_cast<QWaylandXdgSurface *>(xdgSurface);
    QWaylandXdgToplevel *top = xdg ? xdg->toplevel() : nullptr;
    m_top = top;
    auto names = [this, top] {
        m_appId = top ? top->appId() : QString();
        m_title = top && !top->title().isEmpty() ? top->title()
                : !m_appId.isEmpty() ? m_appId : QStringLiteral("Wayland");
        emit titleChanged();
    };
    names();
    if (top) {
        connect(top, &QWaylandXdgToplevel::titleChanged, this, names);
        connect(top, &QWaylandXdgToplevel::appIdChanged, this, names);
        // the client asks: full screen or back (F11 in a browser, a video)
        connect(top, &QWaylandXdgToplevel::setFullscreen, this, [this] { emit fullscreenRequested(this, true); });
        connect(top, &QWaylandXdgToplevel::unsetFullscreen, this, [this] { emit fullscreenRequested(this, false); });
        // Qt's own ShellSurfaceItem answers these with the whole screen's
        // size (Chromium asks to be maximized when it was last time: its
        // window stayed 1920x1080 in half a screen, cut off). Ours has the
        // last word, after Qt's handler
        const auto again = [this] { wlConfigure(); };
        connect(top, &QWaylandXdgToplevel::setMaximized, this, again, Qt::QueuedConnection);
        connect(top, &QWaylandXdgToplevel::unsetMaximized, this, again, Qt::QueuedConnection);
        connect(top, &QWaylandXdgToplevel::setFullscreen, this, again, Qt::QueuedConnection);
        connect(top, &QWaylandXdgToplevel::unsetFullscreen, this, again, Qt::QueuedConnection);
    }
    // the buffer's format, at every frame: XRGB8888 shm (Wine, most shm
    // clients) -> xrgb. Qt calls a surface opaque only when the client set
    // an opaque region (Wine sets none), so its alpha bytes were read: the
    // corner mask's layer took Wine's 0s under ClearType text and the
    // letters came out white.
    if (QWaylandSurface *surf = xdg ? xdg->surface() : nullptr) {
        QPointer<QWaylandSurface> ps(surf);
        auto check = [this, ps] {
            QWaylandView *v = ps ? ps->primaryView() : nullptr;
            if (!v) return;
            const QWaylandBufferRef ref = v->currentBuffer();
            if (!ref.hasBuffer() || !ref.wl_buffer()) return;
            bool x = false;
            if (ref.isSharedMemory())
                if (struct wl_shm_buffer *shm = wl_shm_buffer_get(ref.wl_buffer()))
                    x = wl_shm_buffer_get_format(shm) == WL_SHM_FORMAT_XRGB8888;
            if (x != m_xrgb) { m_xrgb = x; emit xrgbChanged(); }
        };
        // at redraw the view may still hold the frame before (it takes the
        // new one when the scene renders): once more a moment later -- a
        // window that draws once (a dialog) has no next frame to wait for
        connect(surf, &QWaylandSurface::redraw, this, [this, check] {
            check();
            QTimer::singleShot(100, this, check);
        });
    }
}

ZClient::~ZClient()
{
    if (m_c2s >= 0) ::close(m_c2s);
    if (m_s2c >= 0) ::close(m_s2c);
    if (m_shm) munmap(m_shm, m_shmBytes);
}

bool ZClient::start(uint32_t shmBytes)
{
    int c2s[2], s2c[2];
    if (pipe(c2s) < 0) return false;
    if (pipe(s2c) < 0) { ::close(c2s[0]); ::close(c2s[1]); return false; }
    long shm = sys_shm_create(shmBytes);
    if (shm < 0) { ::close(c2s[0]); ::close(c2s[1]); ::close(s2c[0]); ::close(s2c[1]); return false; }

    // ours: never inherited by later spawns, never block the WM
    fcntl(c2s[0], F_SETFD, FD_CLOEXEC);
    fcntl(s2c[1], F_SETFD, FD_CLOEXEC);
    fcntl(c2s[0], F_SETFL, O_NONBLOCK);
    fcntl(s2c[1], F_SETFL, O_NONBLOCK);

    const QByteArray p = m_path.toLocal8Bit();
    char a1[16], a2[16], a3[16];
    snprintf(a1, sizeof a1, "%d", c2s[1]);
    snprintf(a2, sizeof a2, "%d", s2c[0]);
    snprintf(a3, sizeof a3, "%ld", shm);
    const char *argv[] = { p.constData(), a1, a2, a3, nullptr };
    m_pid = sys_spawn_argv(p.constData(), argv);

    ::close(c2s[1]);
    ::close(s2c[0]);
    if (m_pid < 0) { ::close(c2s[0]); ::close(s2c[1]); ::close((int)shm); return false; }

    m_c2s = c2s[0];
    m_s2c = s2c[1];
    m_shmBytes = shmBytes;
    void *map = mmap(nullptr, shmBytes, PROT_READ | PROT_WRITE, MAP_SHARED, (int)shm, 0);
    ::close((int)shm);
    m_shm = (map == MAP_FAILED) ? nullptr : (uint32_t *)map;
    fprintf(stderr, "[zerp2] client %d: %s pid %ld (c2s %d/%d s2c %d/%d shm %ld)\n",
            m_id, p.constData(), m_pid, c2s[0], c2s[1], s2c[0], s2c[1], shm);
    return m_shm != nullptr;
}

void ZClient::setFocused(bool f)
{
    if (f == m_focused) return;
    m_focused = f;
    if (m_wayland) wlConfigure();   // "activated" is part of the state
    emit focusedChanged();
}

void ZClient::setFullscreen(bool f)
{
    if (f == m_fullscreen) return;
    m_fullscreen = f;
    if (m_wayland) wlConfigure();
    emit fullscreenChanged();
}

// the size and the state, as xdg_toplevel.configure: a tile is
// "maximized" (no shadows, no rounded corners of its own, its size is not
// a suggestion), the focused one "activated"
// the toplevel, while both it and its surface live (the surface's own
// pointer to it is left dangling when the client destroys the toplevel)
QWaylandXdgToplevel *ZClient::toplevel() const
{
    return m_xdg && m_top ? qobject_cast<QWaylandXdgToplevel *>(m_top.data()) : nullptr;
}

void ZClient::wlConfigure()
{
    QWaylandXdgToplevel *top = toplevel();
    if (!top || m_wlSize.isEmpty()) return;
    QList<QWaylandXdgToplevel::State> st;
    st << (m_fullscreen ? QWaylandXdgToplevel::FullscreenState : QWaylandXdgToplevel::MaximizedState);
    if (m_focused) st << QWaylandXdgToplevel::ActivatedState;
    top->sendConfigure(m_wlSize, st);
}

// the focused Wayland client gets the keyboard
void ZClient::wlKeyboardFocus(bool on)
{
    auto *xdg = qobject_cast<QWaylandXdgSurface *>(m_xdg.data());
    QWaylandSurface *surf = xdg ? xdg->surface() : nullptr;
    if (!surf || !surf->compositor()) return;
    if (QWaylandSeat *seat = surf->compositor()->defaultSeat())
        seat->setKeyboardFocus(on ? surf : nullptr);
}

long ZClient::pid() const
{
    if (!m_wayland) return m_pid;
    auto *xdg = qobject_cast<QWaylandXdgSurface *>(m_xdg.data());
    QWaylandSurface *surf = xdg ? xdg->surface() : nullptr;
    return surf && surf->client() ? (long)surf->client()->processId() : 0;
}

void ZClient::configure(int x, int y, int w, int h)
{
    m_geom = QRect(x, y, w, h);
    if (m_wayland) {
        Q_UNUSED(x); Q_UNUSED(y);
        const QSize sz(qMax(w, 8), qMax(h, 8));
        if (sz == m_wlSize) return;
        m_wlSize = sz;
        wlConfigure();
        return;
    }
    if (w < 8) w = 8;
    if (h < 8) h = 8;
    if ((uint64_t)w * (uint64_t)h * 4 > m_shmBytes) return;   // can't exceed the buffer
    if (m_pendW ? (w == m_pendW && h == m_pendH) : (w == m_bufW && h == m_bufH)) return;
    fprintf(stderr, "[zerp2] client %d configure %dx%d\n", m_id, w, h);
    if (m_bufW <= 0) {           // first size: nothing on screen yet to protect
        m_bufW = w;
        m_bufH = h;
        m_dirty = true;
        m_damage = QRect(0, 0, w, h);
        emit damaged();
    } else if (w == m_bufW && h == m_bufH) {
        m_pendW = m_pendH = 0;   // back to what is already drawn
    } else {
        // keep showing the old frame (old stride) until the client has
        // drawn at the new size -- reading it with the new stride smeared
        // it into stripes
        m_pendW = w;
        m_pendH = h;
        m_pendSince = QDateTime::currentMSecsSinceEpoch();
    }
    ZerpMsg m = { ZERP_MSG_TILE_RECT, (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h };
    send(m);
}

void ZClient::adoptPending()
{
    m_bufW = m_pendW;
    m_bufH = m_pendH;
    m_pendW = m_pendH = 0;
    m_dirty = true;
    m_damage = QRect(0, 0, m_bufW, m_bufH);
    emit damaged();
}

void ZClient::close()
{
    if (m_wayland) {
        if (QWaylandXdgToplevel *top = toplevel()) top->sendClose();
        return;
    }
    if (m_pid > 0) ::kill((pid_t)m_pid, SIGTERM);
}

bool ZClient::alive() const
{
    if (m_wayland) return toplevel() != nullptr;
    return m_pid > 0 && sys_process_alive(m_pid) == 1;
}

void ZClient::sendMouse(int x, int y, uint32_t buttons, bool motion)
{
    if (m_bufW <= 0) return;
    x = qBound(0, x, m_bufW - 1);
    y = qBound(0, y, m_bufH - 1);
    ZerpMsg m = { ZERP_MSG_INPUT_MOUSE, (uint32_t)x, (uint32_t)y, buttons, 0 };
    send(m, motion);
}

// PC scancode set 1 -> Linux input key code (what Wayland's keymaps use).
// Without the E0 prefix they are the same numbers.
static int evdevKey(bool e0, int code)
{
    if (!e0) return code;
    switch (code) {
    case 0x1C: return 96;    // keypad Enter
    case 0x1D: return 97;    // right Ctrl
    case 0x35: return 98;    // keypad /
    case 0x37: return 99;    // Print Screen
    case 0x38: return 100;   // right Alt
    case 0x47: return 102;   // Home
    case 0x48: return 103;   // Up
    case 0x49: return 104;   // Page Up
    case 0x4B: return 105;   // Left
    case 0x4D: return 106;   // Right
    case 0x4F: return 107;   // End
    case 0x50: return 108;   // Down
    case 0x51: return 109;   // Page Down
    case 0x52: return 110;   // Insert
    case 0x53: return 111;   // Delete
    case 0x5B: return 125;   // left Super
    case 0x5C: return 126;   // right Super
    case 0x5D: return 127;   // Menu
    }
    return 0;
}
int zerpEvdevKey(bool e0, int code) { return evdevKey(e0, code); }

// a raw key to a surface that is not a window (a shell's layer surface)
void zerpKeyToSurface(QWaylandSurface *surf, bool e0, uint8_t scancode, Qt::KeyboardModifiers mods)
{
    const int key = evdevKey(e0, scancode & 0x7F);
    if (!surf || !surf->compositor() || !key) return;
    QWaylandSeat *seat = surf->compositor()->defaultSeat();
    if (!seat) return;
    if (seat->keyboardFocus() != surf) seat->setKeyboardFocus(surf);
    QKeyEvent ke((scancode & 0x80) ? QEvent::KeyRelease : QEvent::KeyPress, Qt::Key_unknown, mods, quint32(key + 8), 0, 0);
    seat->sendFullKeyEvent(&ke);
}

void ZClient::sendKey(bool e0, uint8_t scancode, Qt::KeyboardModifiers mods)
{
    if (m_wayland) {
        auto *xdg = qobject_cast<QWaylandXdgSurface *>(m_xdg.data());
        QWaylandSurface *surf = xdg ? xdg->surface() : nullptr;
        const int key = evdevKey(e0, scancode & 0x7F);
        if (!surf || !surf->compositor() || !key) return;
        QWaylandSeat *seat = surf->compositor()->defaultSeat();
        if (!seat) return;
        if (seat->keyboardFocus() != surf) seat->setKeyboardFocus(surf);
        // xkb key codes are the Linux ones + 8. As a full key event: Qt
        // then brings the client's modifier state in line with `mods`
        // (wl_keyboard.modifiers) before the key -- sent bare, Shift+A
        // arrived as a and Ctrl+C as c
        QKeyEvent ke((scancode & 0x80) ? QEvent::KeyRelease : QEvent::KeyPress, Qt::Key_unknown, mods,
                     quint32(key + 8), 0, 0);
        seat->sendFullKeyEvent(&ke);
        return;
    }
    if (e0) { ZerpMsg p = { ZERP_MSG_INPUT_KEY, 0xE0, 0, 0, 0 }; m_out.append(p); }
    ZerpMsg k = { ZERP_MSG_INPUT_KEY, scancode, 0, 0, 0 };
    m_out.append(k);
    m_outTailMotion = false;
    flush();
}

void ZClient::send(const ZerpMsg &m, bool motion)
{
    // pure motion replaces queued pure motion: only the last position counts
    if (motion && !m_out.isEmpty() && m_outTailMotion) {
        m_out.last() = m;
        flush();
        return;
    }
    if (m_out.size() >= kOutboxMax) {
        // the client stopped reading: drop motion, keep everything else
        if (motion) return;
        for (int i = 0; i < m_out.size(); i++)
            if (m_out[i].type == ZERP_MSG_INPUT_MOUSE) { m_out.remove(i); break; }
    }
    m_out.append(m);
    m_outTailMotion = motion;
    flush();
}

void ZClient::flush()
{
    while (!m_out.isEmpty()) {
        if (::write(m_s2c, &m_out.first(), sizeof(ZerpMsg)) != (ssize_t)sizeof(ZerpMsg)) return;
        m_out.removeFirst();
    }
    m_outTailMotion = false;
}

bool ZClient::pump(QVector<QString> *spawnRequests)
{
    if (m_wayland) return toplevel() != nullptr;
    if (m_c2s < 0) return false;
    flush();
    char buf[4096];
    for (;;) {
        ssize_t n = ::read(m_c2s, buf, sizeof buf);
        if (n == 0) return false;          // every writer gone: the client exited
        if (n < 0) break;                  // -EAGAIN: nothing more now
        m_rx.append(buf, (int)n);
    }
    int off = 0;
    bool closed = false;
    while (m_rx.size() - off >= 4) {
        uint32_t type;
        memcpy(&type, m_rx.constData() + off, 4);
        const int size = (type == ZERP_MSG_SPAWN) ? (int)sizeof(ZerpSpawnMsg) : (int)sizeof(ZerpMsg);
        if (m_rx.size() - off < size) break;
        if (type == ZERP_MSG_SPAWN) {
            ZerpSpawnMsg sm;
            memcpy(&sm, m_rx.constData() + off, sizeof sm);
            sm.path[sizeof(sm.path) - 1] = 0;
            spawnRequests->append(QString::fromLocal8Bit(sm.path));
        } else {
            ZerpMsg m;
            memcpy(&m, m_rx.constData() + off, sizeof m);
            if (m.type == ZERP_MSG_DAMAGE) {
                static int logged[64];
                if (m_id < 64 && !logged[m_id]++) fprintf(stderr, "[zerp2] client %d first damage %ux%u\n", m_id, m.w, m.h);
                if (m_pendW && m.x == 0 && m.y == 0 && int(m.w) == m_pendW && int(m.h) == m_pendH) {
                    adoptPending();   // a full frame at the new size
                } else if (!m_pendW) {
                    m_damage |= QRect(int(m.x), int(m.y), int(m.w), int(m.h)) & QRect(0, 0, m_bufW, m_bufH);
                    m_dirty = true; emit damaged();
                }
            }
            else if (m.type == ZERP_MSG_CLOSE) closed = true;
            else if (m.type == ZERP_MSG_ALPHA) {
                const bool a = m.x != 0;
                if (a != m_alpha) { m_alpha = a; m_dirty = true; emit alphaChanged(); emit damaged(); }
            }
        }
        off += size;
    }
    m_rx.remove(0, off);
    // a client that never sends one full frame: switch anyway
    if (m_pendW && QDateTime::currentMSecsSinceEpoch() - m_pendSince > 250) adoptPending();
    return !closed;
}

// ---------------------------------------------------------------- ZClientModel

QVariant ZClientModel::data(const QModelIndex &i, int role) const
{
    if (role != ClientRole || i.row() < 0 || i.row() >= m_list.size()) return {};
    return QVariant::fromValue<QObject *>(m_list[i.row()]);
}

void ZClientModel::add(ZClient *c)
{
    beginInsertRows(QModelIndex(), m_list.size(), m_list.size());
    m_list.append(c);
    endInsertRows();
}

void ZClientModel::remove(ZClient *c)
{
    const int r = m_list.indexOf(c);
    if (r < 0) return;
    beginRemoveRows(QModelIndex(), r, r);
    m_list.removeAt(r);
    endRemoveRows();
}

// ---------------------------------------------------------------- ZServer

ZServer::ZServer(uint32_t shmBytes, QObject *parent) : QObject(parent), m_shmBytes(shmBytes)
{
    // Zerp's own clients' messages, read every 4 ms -- only while there
    // are any (Wayland windows come by the compositor's own events: the
    // timer ran for nothing, 250 wakeups a second)
    connect(&m_pump, &QTimer::timeout, this, &ZServer::pumpAll);
    connect(&m_reaper, &QTimer::timeout, this, &ZServer::reap);
    m_reaper.start(500);
}

QList<QObject *> ZServer::clients() const
{
    QList<QObject *> l;
    for (ZClient *c : m_clients) l.append(c);
    return l;
}

int ZServer::spawn(const QString &path)
{
    auto *c = new ZClient(m_nextId++, path, this);
    c->setWorkspace(m_workspace);
    if (!c->start(m_shmBytes)) {
        fprintf(stderr, "[zerp2] could not start %s\n", qPrintable(path));
        delete c;
        return -1;
    }
    if (layout() != ZERP_LAYOUT_US) c->sendLayout(layout());
    m_clients.append(c);
    m_model.add(c);
    emit clientsChanged();
    focus(c);
    if (!m_pump.isActive()) m_pump.start(4);
    return c->id();
}

void ZServer::addWayland(QObject *xdgSurface)
{
    auto *xdg = qobject_cast<QWaylandXdgSurface *>(xdgSurface);
    if (!xdg) return;
    auto *c = new ZClient(m_nextId++, xdgSurface, this);
    c->setWorkspace(m_workspace);
    connect(c, &ZClient::fullscreenRequested, this, [this](ZClient *w, bool on) {
        if (w->fullscreen() == on) return;
        w->setFullscreen(on);
        emit layoutChanged();
    });
    // the window goes with its surface (the client closed it, or exited)
    connect(xdg, &QObject::destroyed, this, &ZServer::reap, Qt::QueuedConnection);
    if (xdg->toplevel()) connect(xdg->toplevel(), &QObject::destroyed, this, &ZServer::reap, Qt::QueuedConnection);
    fprintf(stderr, "[zerp2] wayland window %d: %s\n", c->id(), qPrintable(c->title()));
    m_clients.append(c);
    m_model.add(c);
    emit clientsChanged();
    focus(c);
}

bool ZServer::run(const QString &command)
{
    // through the shell: PATH, arguments, and scripts (xrun) -- the
    // kernel's spawn starts ELF programs only
    const QByteArray cmd = command.toLocal8Bit();
    if (cmd.trimmed().isEmpty()) return false;
    // our own terminal as a Zerp client of its own (as the first one): its
    // see-through window gets the frosted glass behind it -- through the
    // shell it inherited QT_QPA_PLATFORM=wayland and came up as a plain
    // Wayland window, opaque, every terminal but the first
    const QString c = command.trimmed();
    if (c == QLatin1String("/usr/bin/term") || c == QLatin1String("term")) return spawn(QStringLiteral("/usr/bin/term")) >= 0;
    const char *argv[] = { "/bin/sh", "-c", cmd.constData(), nullptr };
    const long pid = sys_spawn_argv("/bin/sh", argv);
    fprintf(stderr, "[zerp2] run %s: pid %ld\n", cmd.constData(), pid);
    return pid > 0;
}

void ZServer::focus(QObject *o)
{
    auto *c = qobject_cast<ZClient *>(o);
    if (c == m_focused) return;
    if (m_focused) {
        m_focused->setFocused(false);
        if (m_focused->wayland()) m_focused->wlKeyboardFocus(false);
    }
    m_focused = c;
    if (c) {
        c->setFocused(true);
        if (c->wayland()) c->wlKeyboardFocus(true);
    }
    emit focusChanged();
}

void ZServer::refocus()
{
    // newest window on the current workspace
    for (int i = m_clients.size() - 1; i >= 0; i--)
        if (m_clients[i]->workspace() == m_workspace) { focus(m_clients[i]); return; }
    focus(nullptr);
}

void ZServer::setWorkspace(int w)
{
    if (w == m_workspace || w < 1 || w > 9) return;
    m_workspace = w;
    emit workspaceChanged();
    refocus();
}

void ZServer::closeFocused()
{
    if (m_focused) m_focused->close();
}

void ZServer::moveFocusedTo(int w)
{
    if (!m_focused || w < 1 || w > 9 || w == m_workspace) return;
    m_focused->setWorkspace(w);
    refocus();
}

void ZServer::toggleFullscreen()
{
    if (!m_focused) return;
    m_focused->setFullscreen(!m_focused->fullscreen());
    emit layoutChanged();   // the layout only followed client/workspace changes: the
                            // window stayed tiled (bar and dock hidden) until one
}

void ZServer::focusDirection(int dx, int dy)
{
    emit focusDirectionRequested(dx, dy);
}

int ZServer::countOn(int w) const
{
    int n = 0;
    for (ZClient *c : m_clients) if (c->workspace() == w) n++;
    return n;
}

void ZServer::setLayouts(const QVector<int> &layouts)
{
    if (layouts.isEmpty() || layouts == m_layouts) return;
    // the layout on stays on if it is still in the list
    const int now = layout();
    m_layouts = layouts;
    m_layoutIdx = qMax(0, int(m_layouts.indexOf(now)));
    applyLayout();
    emit keyboardLayoutChanged();
}

void ZServer::setLayoutIndex(int i)
{
    if (i < 0 || i >= m_layouts.size() || i == m_layoutIdx) return;
    m_layoutIdx = i;
    applyLayout();
    fprintf(stderr, "[zerp2] keyboard layout %s\n", ZERP_LAYOUT_XKB[layout()]);
    emit keyboardLayoutChanged();
}

QString ZServer::layoutShort() const { return QString::fromLatin1(ZERP_LAYOUT_SHORT[layout()]); }
QString ZServer::layoutName() const { return QString::fromLatin1(ZERP_LAYOUT_NAME[layout()]); }

QString ZServer::layoutList() const
{
    QStringList l;
    for (int x : m_layouts) l << QString::fromLatin1(ZERP_LAYOUT_XKB[x]);
    return l.join(QChar(','));
}

// to every client: Zerp ones are told, Wayland ones get the layout's xkb
// keymap (the seat sends it to each keyboard)
void ZServer::applyLayout()
{
    int told = 0;
    for (ZClient *c : m_clients) {
        if (c->wayland()) continue;
        c->sendLayout(layout());
        told++;
        // (the layout stayed per window on the laptop: a terminal on
        // another workspace kept the old one -- which one did not get it)
        if (c->pendingOut())
            fprintf(stderr, "[zerp2] client %d (ws %d): the layout waits, %d messages queued\n",
                    c->id(), c->workspace(), c->pendingOut());
    }
    fprintf(stderr, "[zerp2] layout %s to %d windows\n", ZERP_LAYOUT_XKB[layout()], told);
    auto *comp = qobject_cast<QWaylandCompositor *>(m_compositor.data());
    QWaylandSeat *seat = comp ? comp->defaultSeat() : nullptr;
    if (seat && seat->keymap()) seat->keymap()->setLayout(QString::fromLatin1(ZERP_LAYOUT_XKB[layout()]));
}

void ZServer::remove(const QVector<ZClient *> &gone, const char *why)
{
    if (gone.isEmpty()) return;
    for (ZClient *c : gone) {
        fprintf(stderr, "[zerp2] client %d %s\n", c->id(), why);
        m_clients.removeOne(c);           // out of the layout now
        if (c == m_focused) m_focused = nullptr;
        // still drawn while it closes (Tile.qml: its last frame shrinks
        // and fades), then out of the model too
        c->setClosing();
        QPointer<ZClient> keep(c);
        QTimer::singleShot(320, this, [this, keep] {
            if (!keep) return;
            m_model.remove(keep);
            keep->deleteLater();
        });
    }
    emit clientsChanged();
    if (!m_focused) refocus();
}

void ZServer::pumpAll()
{
    QVector<QString> spawns;
    QVector<ZClient *> gone;
    bool own = false;
    for (ZClient *c : m_clients) {
        if (!c->pump(&spawns)) gone.append(c);
        else if (!c->wayland()) own = true;
    }
    remove(gone, "closed");
    for (const QString &p : spawns) spawn(p);
    if (!own && spawns.isEmpty()) m_pump.stop();   // (spawn() starts it again)
}

void ZServer::reap()
{
    QVector<ZClient *> dead;
    for (ZClient *c : m_clients) if (!c->alive()) dead.append(c);
    remove(dead, "exited");
}

// ---------------------------------------------------------------- ZTexture
//
// One GPU texture per client, updated in place with only the damaged
// rectangle, straight from the shared buffer. (Re-creating the texture
// from the whole buffer on every DAMAGE cost ~100 ms for a full-screen
// terminal and made every cursor blink a dropped frame.)
class ZTexture : public QSGTexture
{
public:
    ZTexture() : m_key(++s_keys) {}
    ~ZTexture() override { delete m_tex; }
    // unique per instance, never an address: a new texture allocated where
    // a deleted one was must not look like it to the renderer's caches
    qint64 comparisonKey() const override { return m_key; }
    QRhiTexture *rhiTexture() const override { return m_tex; }
    QSize textureSize() const override { return m_size; }
    bool hasAlphaChannel() const override { return m_alpha; }
    bool alpha() const { return m_alpha; }
    void setAlpha(bool a) { if (a != m_alpha) { m_alpha = a; m_pending = QRect(QPoint(0, 0), m_view); } }
    bool hasMipmaps() const override { return false; }

    // GUI side (render thread, GUI blocked): what to upload next.
    // `capacity` is the texture's fixed size (the whole shared buffer as
    // a screen-sized image); `size` the part the client draws now.
    void update(const uint32_t *pixels, QSize capacity, QSize size, QRect damage)
    {
        m_pixels = pixels;
        m_size = capacity;
        if (size != m_view) { m_view = size; damage = QRect(QPoint(0, 0), size); }
        m_pending |= damage & QRect(QPoint(0, 0), size);
    }
    QSize view() const { return m_view; }

    void commitTextureOperations(QRhi *rhi, QRhiResourceUpdateBatch *u) override
    {
        if (!m_pixels || m_size.isEmpty()) return;
        if (!m_tex || m_tex->pixelSize() != m_size) {
            delete m_tex;
            m_bgra = rhi->isTextureFormatSupported(QRhiTexture::BGRA8);
            m_tex = rhi->newTexture(m_bgra ? QRhiTexture::BGRA8 : QRhiTexture::RGBA8, m_size);
            m_tex->create();
            // all the client draws, never the whole texture: a part wider
            // than the image makes Qt hand OpenGL a null pointer (Mesa
            // skips it, NVIDIA's driver crashes)
            m_pending = QRect(QPoint(0, 0), m_view);
        }
        m_pending &= QRect(QPoint(0, 0), m_view.boundedTo(m_size));
        if (m_pending.isEmpty()) return;
        // the client's buffer as an image (0xAARRGGBB words = BGRA bytes),
        // laid out at its current width
        QImage whole(reinterpret_cast<const uchar *>(m_pixels), m_view.width(), m_view.height(),
                     m_view.width() * 4, m_alpha ? QImage::Format_ARGB32_Premultiplied : QImage::Format_RGB32);
        QRhiTextureSubresourceUploadDescription d;
        if (m_bgra) {
            d = QRhiTextureSubresourceUploadDescription(whole);
            d.setSourceTopLeft(m_pending.topLeft());
            d.setSourceSize(m_pending.size());
        } else {
            // no BGRA textures: swizzle just the damaged part
            d = QRhiTextureSubresourceUploadDescription(
                whole.copy(m_pending).convertToFormat(m_alpha ? QImage::Format_RGBA8888_Premultiplied
                                                              : QImage::Format_RGBX8888));
        }
        d.setDestinationTopLeft(m_pending.topLeft());
        u->uploadTexture(m_tex, QRhiTextureUploadDescription({ 0, 0, d }));
        m_pending = QRect();
    }

private:
    QRhiTexture *m_tex = nullptr;
    QSize m_size, m_view;
    const uint32_t *m_pixels = nullptr;
    QRect m_pending;
    bool m_bgra = true;
    bool m_alpha = false;   // premultiplied alpha: the node blends
    qint64 m_key;
    static inline qint64 s_keys = 0;
};

// ---------------------------------------------------------------- ZSurface

ZSurface::ZSurface()
{
    setFlag(ItemHasContents, true);
    setAcceptedMouseButtons(Qt::LeftButton | Qt::RightButton | Qt::MiddleButton);
    setAcceptHoverEvents(true);
}

void ZSurface::setClient(QObject *o)
{
    auto *c = qobject_cast<ZClient *>(o);
    if (c == m_client) return;
    if (m_client) disconnect(m_client, nullptr, this, nullptr);
    m_client = c;
    if (c) connect(c, &ZClient::damaged, this, &QQuickItem::update);
    emit clientChanged();
    update();
}

QSGNode *ZSurface::updatePaintNode(QSGNode *old, UpdatePaintNodeData *)
{
    auto *node = static_cast<QSGSimpleTextureNode *>(old);
    if (!m_client || !m_client->pixels() || m_client->bufWidth() <= 0) {
        static int warned;
        if (warned++ < 8) fprintf(stderr, "[zerp2] surface without pixels: client=%p pixels=%p w=%d\n",
                                  (void *)m_client, m_client ? (const void *)m_client->pixels() : nullptr,
                                  m_client ? m_client->bufWidth() : -1);
        delete node;
        return nullptr;
    }
    if (node && static_cast<ZTexture *>(node->texture())->alpha() != m_client->alpha()) {
        delete node;          // blending is decided when the texture is set
        node = nullptr;
    }
    if (!node) {
        node = new QSGSimpleTextureNode;
        node->setOwnsTexture(true);
        node->setFiltering(QSGTexture::Linear);
        auto *t = new ZTexture;
        t->setAlpha(m_client->alpha());
        node->setTexture(t);
    }
    auto *tex = static_cast<ZTexture *>(node->texture());
    const QSize bufSize(m_client->bufWidth(), m_client->bufHeight());
    if (m_client->takeDirty() || tex->view() != bufSize) {
        // the texture never changes size (the renderer caches it); a
        // resized client is a different region of it
        const QScreen *scr = window()->screen();
        QSize cap = scr ? scr->size() : QSize(1920, 1080);
        if (uint64_t(cap.width()) * cap.height() * 4 > m_client->bufferBytes())
            cap = bufSize;
        cap = cap.expandedTo(bufSize);
        tex->update(m_client->pixels(), cap, bufSize, m_client->takeDamage());
        node->markDirty(QSGNode::DirtyMaterial);
    }
    node->setSourceRect(QRectF(0, 0, bufSize.width(), bufSize.height()));
    node->setRect(boundingRect());
    return node;
}

void ZSurface::forward(const QPointF &p, Qt::MouseButtons b, bool motion)
{
    if (!m_client || width() <= 0 || height() <= 0) return;
    // item size may still be animating towards the client's size: scale
    const int x = int(p.x() * m_client->bufWidth() / width());
    const int y = int(p.y() * m_client->bufHeight() / height());
    uint32_t mask = 0;
    if (b & Qt::LeftButton) mask |= 1;
    if (b & Qt::RightButton) mask |= 2;
    if (b & Qt::MiddleButton) mask |= 4;
    m_client->sendMouse(x, y, mask, motion);
}

void ZSurface::mousePressEvent(QMouseEvent *e)
{
    emit pressed();
    forward(e->position(), e->buttons(), false);
    e->accept();
}

void ZSurface::mouseReleaseEvent(QMouseEvent *e) { forward(e->position(), e->buttons(), false); e->accept(); }
void ZSurface::mouseMoveEvent(QMouseEvent *e) { forward(e->position(), e->buttons(), true); e->accept(); }
void ZSurface::hoverMoveEvent(QHoverEvent *e) { forward(e->position(), Qt::NoButton, true); e->accept(); }

void ZSurface::wheelEvent(QWheelEvent *e)
{
    if (!m_client || width() <= 0 || height() <= 0) return;
    const int steps = -e->angleDelta().y() / 120;   // + = down, as the PS/2 wheel
    if (!steps) return;
    const int x = int(e->position().x() * m_client->bufWidth() / width());
    const int y = int(e->position().y() * m_client->bufHeight() / height());
    uint32_t mask = 0;
    if (e->buttons() & Qt::LeftButton) mask |= 1;
    mask |= uint32_t(uint8_t(int8_t(qBound(-127, steps, 127)))) << 8;
    m_client->sendMouse(x, y, mask, false);
    e->accept();
}

// "~/" is the user's home
static QString homed(const QString &p)
{
    return p.startsWith(QLatin1String("~/")) ? qEnvironmentVariable("HOME") + p.mid(1) : p;
}

QString ZServer::readFile(const QString &path) const
{
    QFile f(homed(path));
    if (!f.open(QIODevice::ReadOnly)) return QString();
    return QString::fromUtf8(f.readAll());
}

bool ZServer::writeFile(const QString &path, const QString &text) const
{
    const QString p = homed(path);
    QDir().mkpath(QFileInfo(p).absolutePath());
    QSaveFile f(p);
    if (!f.open(QIODevice::WriteOnly)) return false;
    f.write(text.toUtf8());
    return f.commit();
}

// Hyprland's colours: rgba(rrggbbaa), rgb(rrggbb), 0xaarrggbb; a gradient
// is several of them (and an angle, "45deg", not used: ours turns)
static bool hyprColor(const QString &t, QColor *c)
{
    QString h;
    bool alphaLast = true;
    if (t.startsWith(QLatin1String("rgba(")) && t.endsWith(')')) h = t.mid(5, t.size() - 6);
    else if (t.startsWith(QLatin1String("rgb(")) && t.endsWith(')')) h = t.mid(4, t.size() - 5) + QLatin1String("ff");
    else if (t.startsWith(QLatin1String("0x"))) { h = t.mid(2); alphaLast = false; }
    else return false;
    bool ok = false;
    const uint v = h.toUInt(&ok, 16);
    if (!ok || h.size() != 8) return false;
    *c = alphaLast ? QColor((v >> 24) & 255, (v >> 16) & 255, (v >> 8) & 255, v & 255)
                   : QColor((v >> 16) & 255, (v >> 8) & 255, v & 255, (v >> 24) & 255);
    return true;
}

bool ZServer::setBlur(const QString &what)
{
    if (what == QLatin1String("on")) m_blurOn = true;
    else if (what == QLatin1String("off")) m_blurOn = false;
    else if (what == QLatin1String("toggle")) m_blurOn = !m_blurOn;
    else if (what == QLatin1String("weak")) m_blurLevel = 1;      // (how strong: on or off stays)
    else if (what == QLatin1String("normal")) m_blurLevel = 2;
    else if (what == QLatin1String("strong")) m_blurLevel = 3;
    else return false;
    emit styleChanged();
    return true;
}

bool ZServer::keyword(const QString &name, const QString &value)
{
    const QString n = name.trimmed().toLower();
    if (n != QLatin1String("general:col.active_border") && n != QLatin1String("general:col.inactive_border")) return false;
    QVariantList cs;
    for (const QString &t : value.split(' ', Qt::SkipEmptyParts)) { QColor c; if (hyprColor(t, &c)) cs.append(c); }
    if (cs.isEmpty()) return false;
    if (n.endsWith(QLatin1String("active_border")) && !n.contains(QLatin1String("inactive"))) m_activeBorder = cs;
    else m_inactiveBorder = cs.first().value<QColor>();
    emit styleChanged();
    return true;
}
