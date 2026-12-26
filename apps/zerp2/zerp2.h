// WynlandOS - Zerp 2.0: client hosting for the Qt Quick WM.
//
// Two kinds of clients, tiled alike:
//  - Zerp clients (zerp_term, the Qt apps through the qwynlandfb plugin):
//    spawned with a c2s pipe, an s2c pipe and a shared-memory pixel buffer
//    (argv[1..3]), they render into the buffer at the size of their
//    TILE_RECT and report DAMAGE; a ZSurface item shows the buffer.
//  - Wayland clients (any program speaking xdg-shell; Shell.qml runs the
//    compositor): a ShellSurfaceItem shows the surface, the size goes out
//    as an xdg_toplevel configure.
// QML owns the layout (tiling, workspaces, animations) and tells each
// client its size.
#pragma once

#include <QtCore/QAbstractListModel>
#include <QtCore/QCoreApplication>
#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QRect>
#include <QtCore/QSize>
#include <QtCore/QTimer>
#include <QtCore/QVector>
#include <QtQuick/QQuickItem>
#include <cstdint>

class QWaylandXdgToplevel;

extern "C" {
#include "../../zerp_protocol.h"
#include "../../zerp_layouts.h"
}

class ZClient : public QObject
{
    Q_OBJECT
    Q_PROPERTY(int id READ id CONSTANT)
    Q_PROPERTY(QString title READ title NOTIFY titleChanged)
    Q_PROPERTY(QString appId READ appId NOTIFY titleChanged)
    /* a Wayland client: shellSurface is its QWaylandXdgSurface */
    Q_PROPERTY(bool wayland READ wayland CONSTANT)
    Q_PROPERTY(QObject *shellSurface READ shellSurface CONSTANT)
    Q_PROPERTY(int workspace READ workspace WRITE setWorkspace NOTIFY workspaceChanged)
    Q_PROPERTY(bool focused READ focused NOTIFY focusedChanged)
    Q_PROPERTY(bool fullscreen READ fullscreen WRITE setFullscreen NOTIFY fullscreenChanged)
    /* the client draws with alpha (ZERP_MSG_ALPHA): blended, glass behind */
    Q_PROPERTY(bool alpha READ alpha NOTIFY alphaChanged)
    /* a Wayland client's shm buffer is XRGB8888: its alpha bytes mean
       nothing (Wine's GDI leaves 0 under text) and must not be read */
    Q_PROPERTY(bool xrgb READ xrgb NOTIFY xrgbChanged)
    /* gone, but still drawn a moment (its last frame) while it closes */
    Q_PROPERTY(bool closing READ closing NOTIFY closingChanged)
public:
    ZClient(int id, const QString &path, QObject *parent);
    ZClient(int id, QObject *xdgSurface, QObject *parent);   // a Wayland toplevel
    ~ZClient() override;

    bool start(uint32_t shmBytes);
    int id() const { return m_id; }
    int pendingOut() const { return m_out.size(); }   // messages the s2c pipe had no room for yet
    QString title() const { return m_title; }
    QString appId() const { return m_appId; }
    int workspace() const { return m_workspace; }
    void setWorkspace(int w) { if (w != m_workspace) { m_workspace = w; emit workspaceChanged(); } }
    bool focused() const { return m_focused; }
    void setFocused(bool f);
    bool fullscreen() const { return m_fullscreen; }
    bool alpha() const { return m_alpha; }
    bool xrgb() const { return m_xrgb; }
    bool closing() const { return m_closing; }
    void setClosing() { if (!m_closing) { m_closing = true; emit closingChanged(); } }
    void setFullscreen(bool f);
    bool wayland() const { return m_wayland; }
    QObject *shellSurface() const { return m_xdg; }
    QRect geometry() const { return m_geom; }   // where the layout put it (configure)
    long pid() const;

    // QML: the size the client should render at (the layout's target,
    // not the animated in-between sizes)
    Q_INVOKABLE void configure(int x, int y, int w, int h);
    Q_INVOKABLE void close();

    void sendMouse(int x, int y, uint32_t buttons, bool motion);
    void wlKeyboardFocus(bool on);
    // a raw scancode (release bit 7); mods: the modifiers held, for
    // Wayland clients (their xkb state follows them)
    void sendKey(bool e0, uint8_t scancode, Qt::KeyboardModifiers mods = Qt::NoModifier);
    // the keyboard layout now (ZERP_LAYOUT_*): what its scancodes type
    void sendLayout(int layout) { send(ZerpMsg{ ZERP_MSG_LAYOUT, uint32_t(layout), 0, 0, 0 }); }
    // drains c2s; returns false once the client is gone
    bool pump(QVector<QString> *spawnRequests);
    bool alive() const;

    // pixels, for ZSurface (render thread, GUI thread blocked)
    const uint32_t *pixels() const { return m_shm; }
    uint32_t bufferBytes() const { return m_shmBytes; }
    int bufWidth() const { return m_bufW; }
    int bufHeight() const { return m_bufH; }
    bool takeDirty() { bool d = m_dirty; m_dirty = false; return d; }
    // union of DAMAGE since the last take, in buffer coordinates (the
    // whole buffer after a resize)
    QRect takeDamage() { QRect r = m_damage; m_damage = QRect(); return r; }

signals:
    void titleChanged();
    void workspaceChanged();
    void focusedChanged();
    void fullscreenChanged();
    void alphaChanged();
    void xrgbChanged();
    void closingChanged();
    void damaged();
    void fullscreenRequested(ZClient *self, bool on);   // a Wayland client asked

private:
    void send(const ZerpMsg &m, bool motion = false);
    void flush();

    int m_id;
    QString m_path, m_title, m_appId;
    int m_workspace = 1;
    bool m_focused = false, m_fullscreen = false, m_alpha = false, m_closing = false;
    int m_c2s = -1, m_s2c = -1;
    long m_pid = -1;
    uint32_t *m_shm = nullptr;
    uint32_t m_shmBytes = 0;
    QRect m_geom;
    int m_bufW = 0, m_bufH = 0;      // size the client renders at
    // asked for, not yet drawn: the SHM rows are still the old width until
    // the client's first full frame at the new size (or a timeout)
    int m_pendW = 0, m_pendH = 0;
    qint64 m_pendSince = 0;
    void adoptPending();
    bool m_dirty = false;
    QRect m_damage;
    // Wayland
    bool m_wayland = false;
    bool m_xrgb = false;
    QPointer<QObject> m_xdg;         // QWaylandXdgSurface; gone with the client
    QPointer<QObject> m_top;         // its QWaylandXdgToplevel: a client may destroy it first
    QWaylandXdgToplevel *toplevel() const;
    QSize m_wlSize;
    void wlConfigure();
    QByteArray m_rx;
    QVector<ZerpMsg> m_out;          // waiting for room in the s2c pipe
    bool m_outTailMotion = false;
};

// The windows as a list model: adding or removing one inserts/removes a
// row, so QML creates/destroys just that tile (a plain list property made
// the Repeater rebuild every tile on every change).
class ZClientModel : public QAbstractListModel
{
    Q_OBJECT
public:
    enum { ClientRole = Qt::UserRole + 1 };
    using QAbstractListModel::QAbstractListModel;
    int rowCount(const QModelIndex &p = QModelIndex()) const override { return p.isValid() ? 0 : m_list.size(); }
    QVariant data(const QModelIndex &i, int role) const override;
    QHash<int, QByteArray> roleNames() const override { return { { ClientRole, "client" } }; }
    void add(ZClient *c);
    void remove(ZClient *c);
private:
    QVector<ZClient *> m_list;
};

class ZServer : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QList<QObject *> clients READ clients NOTIFY clientsChanged)
    Q_PROPERTY(QObject *model READ model CONSTANT)
    Q_PROPERTY(QObject *focusedClient READ focusedClient NOTIFY focusChanged)
    Q_PROPERTY(int workspace READ workspace WRITE setWorkspace NOTIFY workspaceChanged)
    Q_PROPERTY(bool showFps READ showFps WRITE setShowFps NOTIFY showFpsChanged)
    // the windows' borders (Hyprland's general:col.active_border /
    // inactive_border, set by the shell for its colours): the focused one's
    // gradient (one colour or more), the others' colour
    Q_PROPERTY(QVariantList activeBorder READ activeBorder NOTIFY styleChanged)
    Q_PROPERTY(QColor inactiveBorder READ inactiveBorder NOTIFY styleChanged)
    // the blur behind see-through windows: 0 off, 1 weak, 2 normal, 3 strong
    // (hyprctl dispatch blur off|on|weak|normal|strong|toggle; the shell's settings)
    Q_PROPERTY(int blur READ blur NOTIFY styleChanged)
    // where the pointer is (the canvas pans when it is pushed at an edge)
    Q_PROPERTY(QPoint cursor READ cursor NOTIFY cursorChanged)
    // the keyboard layout: "EN", "RU" (the bar's indicator)
    Q_PROPERTY(QString layoutShort READ layoutShort NOTIFY keyboardLayoutChanged)
    Q_PROPERTY(bool multiLayout READ multiLayout NOTIFY keyboardLayoutChanged)
public:
    explicit ZServer(uint32_t shmBytes, QObject *parent = nullptr);

    // Keyboard layouts (zerp_layouts.h): the ones to switch between
    // (kb_layout in keybinds.conf; us,ru by default) and the one on now.
    // Zerp clients hear it (ZERP_MSG_LAYOUT), Wayland ones get its xkb
    // keymap from the compositor's seat.
    void setCompositor(QObject *waylandCompositor) { m_compositor = waylandCompositor; applyLayout(); }
    QObject *waylandCompositor() const { return m_compositor.data(); }
    void setLayouts(const QVector<int> &layouts);
    int layout() const { return m_layouts.value(m_layoutIdx, 0); }
    int layoutIndex() const { return m_layoutIdx; }
    const QVector<int> &layouts() const { return m_layouts; }
    QString layoutShort() const;
    QString layoutName() const;      // "English (US)", as Hyprland's active_keymap
    QString layoutList() const;      // "us,ru"
    bool multiLayout() const { return m_layouts.size() > 1; }
    Q_INVOKABLE void nextLayout() { setLayoutIndex((m_layoutIdx + 1) % qMax(1, int(m_layouts.size()))); }
    void setLayoutIndex(int i);

    QList<QObject *> clients() const;
    QObject *model() { return &m_model; }
    QObject *focusedClient() const { return m_focused; }
    ZClient *focused() const { return m_focused; }
    int workspace() const { return m_workspace; }
    void setWorkspace(int w);

    Q_INVOKABLE int spawn(const QString &path);
    // Shell.qml's xdg-shell: a new toplevel becomes a window
    Q_INVOKABLE void addWayland(QObject *xdgSurface);
    // start a program that is not a Zerp client (a Wayland one): a shell
    // command line, the session's environment
    Q_INVOKABLE bool run(const QString &command);
    Q_INVOKABLE void logout() { QCoreApplication::quit(); }   // the session ends: wynlogin shows the login screen
    // the session starts again, no password asked (a new screen mode:
    // resolution(1)); the exit status wynlogin knows (apps/accounts/wynlogin.c)
    static constexpr int kRestartExit = 3;
    Q_INVOKABLE void restartSession() { QCoreApplication::exit(kRestartExit); }
    Q_INVOKABLE void focus(QObject *client);
    Q_INVOKABLE void closeFocused();
    Q_INVOKABLE void moveFocusedTo(int workspace);
    Q_INVOKABLE void toggleFullscreen();
    Q_INVOKABLE void focusDirection(int dx, int dy);   // QML layout picks; see Shell.qml
    // the infinite canvas (Shell.qml keeps it, per workspace): on or off,
    // and its zoom -- "+", "-", "fit"
    Q_INVOKABLE void toggleCanvas() { emit canvasToggleRequested(); }
    Q_INVOKABLE void canvasZoom(const QString &how) { emit canvasZoomRequested(how); }
    // the rest of the canvas's actions ("fit", "center", "home", "mark set 2"...)
    Q_INVOKABLE void canvasAction(const QString &what) { emit canvasActionRequested(what); }
    // Alt-Tab: the next (+1) or previous (-1) window by recent use; the
    // choice holds while Alt does
    Q_INVOKABLE void cycleWindows(int dir) { emit cycleRequested(dir); }
    void altReleased() { emit altUp(); }
    // an event for the shell on Hyprland's event socket ("name>>data"):
    // what Zerp would have shown itself (the canvas on, the zoom) is the
    // shell's to show
    Q_INVOKABLE void ipcEvent(const QString &name, const QString &data) { emit ipcEventRequested(name, data); }
    QPoint cursor() const { return m_cursor; }
    void setCursor(const QPoint &p) { if (p != m_cursor) { m_cursor = p; emit cursorChanged(); } }
    // a small file of the session's own (the canvas kept between sessions)
    Q_INVOKABLE QString readFile(const QString &path) const;
    Q_INVOKABLE bool writeFile(const QString &path, const QString &text) const;
    Q_INVOKABLE int countOn(int workspace) const;
    bool showFps() const { return m_showFps; }
    void setShowFps(bool s) { if (s != m_showFps) { m_showFps = s; emit showFpsChanged(); } }
    QVariantList activeBorder() const { return m_activeBorder; }
    QColor inactiveBorder() const { return m_inactiveBorder; }
    int blur() const { return m_blurOn ? m_blurLevel : 0; }
    bool setBlur(const QString &what);
    // `hyprctl keyword NAME VALUE`: false for a keyword Zerp has no use for
    bool keyword(const QString &name, const QString &value);

signals:
    void clientsChanged();
    void layoutChanged();   // a window went full screen or back: tiles move
    void focusChanged();
    void workspaceChanged();
    void focusDirectionRequested(int dx, int dy);
    void canvasToggleRequested();
    void canvasZoomRequested(const QString &how);
    void canvasActionRequested(const QString &what);
    void cycleRequested(int dir);
    void altUp();
    void cursorChanged();
    void showFpsChanged();
    void styleChanged();
    void keyboardLayoutChanged();
    void reloadRequested();   // hyprctl reload: the key bindings and layouts again
    void ipcEventRequested(const QString &name, const QString &data);

private:
    void applyLayout();
    void pumpAll();
    void reap();
    void refocus();
    void remove(const QVector<ZClient *> &gone, const char *why);

    uint32_t m_shmBytes;
    int m_nextId = 1;
    int m_workspace = 1;
    bool m_showFps = false;
    QVariantList m_activeBorder{ QColor(0x6f, 0xb3, 0xff), QColor(0xb3, 0x8b, 0xff) };
    QColor m_inactiveBorder{ 0x2a, 0x2f, 0x3a };
    bool m_blurOn = true;
    int m_blurLevel = 2;
    QPoint m_cursor;
    QVector<ZClient *> m_clients;
    ZClientModel m_model;
    ZClient *m_focused = nullptr;
    QTimer m_pump, m_reaper;
    QVector<int> m_layouts{ 0 };     // ZERP_LAYOUT_US alone until configured
    int m_layoutIdx = 0;
    QPointer<QObject> m_compositor;  // QWaylandCompositor (Shell.qml)
};

// One client's pixels as a QML item; forwards the pointer to the client.
class ZSurface : public QQuickItem
{
    Q_OBJECT
    Q_PROPERTY(QObject *client READ client WRITE setClient NOTIFY clientChanged)

public:
    ZSurface();
    QObject *client() const { return m_client; }
    void setClient(QObject *c);

signals:
    void clientChanged();
    void pressed();

protected:
    QSGNode *updatePaintNode(QSGNode *old, UpdatePaintNodeData *) override;
    void mousePressEvent(QMouseEvent *e) override;
    void mouseReleaseEvent(QMouseEvent *e) override;
    void mouseMoveEvent(QMouseEvent *e) override;
    void hoverMoveEvent(QHoverEvent *e) override;
    void wheelEvent(QWheelEvent *e) override;

private:
    void forward(const QPointF &p, Qt::MouseButtons b, bool motion);
    ZClient *m_client = nullptr;
};
