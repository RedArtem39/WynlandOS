// WynlandOS - Zerp 2.0: key bindings in Hyprland's (classic) syntax.
//
//     $terminal = /usr/bin/term
//     bind  = SUPER, T, exec, $terminal
//     bindr = SUPER, SUPER_L, global, caelestia:launcher
//
// From ~/.config/zerp2/keybinds.conf, or /etc/zerp2/keybinds.conf without
// one (Caelestia's bindings, translated). Flags after "bind": r -- on
// release (a modifier's own release bind fires only if no other key came
// in between: Super alone opens the launcher, Super+T does not), n --
// the key still reaches the window; l and e are accepted. Keys are xkb
// names (T, Return, Page_Down, SUPER_L, F12, ...), any case.
//
// The keyboard layouts too, as Hyprland's input options -- here or, as
// keyboard(1) writes them, in ~/.config/wynland/keyboard.conf (else
// /etc/wynland/keyboard.conf, the login screen's), which wins:
//
//     kb_layout  = us,ru                  (the ones zerp_layouts.h has; us alone by default)
//     kb_options = grp:alt_shift_toggle   (or grp:win_space_toggle)
//
// Zerp gets PC scancodes (set 1): a key here is code + 128 when it came
// after an E0 prefix. Feed every scancode to key(); it says whether the
// window must not see it.
#pragma once

#include <QtCore/QString>
#include <QtCore/QVector>
#include <functional>

class KeyBinds
{
public:
    enum Mod { Shift = 1, Ctrl = 2, Alt = 4, Super = 8 };
    struct Bind {
        int mods = 0;
        int key = 0;              // scancode (+128 for E0)
        bool release = false, pass = false;
        bool repeat = false;      // again and again while the key is held (binde, as Hyprland's)
        QString dispatcher, args;
        int line = 0;
    };
    // run a binding's action; pressed false: its key went up (globals)
    using Run = std::function<void(const Bind &, bool pressed)>;

    void load();                  // the user's file, else the system's; then loadKeyboard()
    // the layouts alone: keyboard.conf (the user's, else the machine's;
    // only the machine's for the login screen)
    void loadKeyboard(bool machineOnly);
    void setRun(Run r) { m_run = std::move(r); }
    // one key event (raw scancode, E0 already folded in; held: the keyboard's
    // own repeat of a key still down); true: swallow it
    bool key(int kid, bool release, bool held = false);
    int count() const { return m_binds.size(); }
    // the modifiers held now (the window's own state is Zerp's business)
    int mods() const { return m_mods; }
    // kb_layout's layouts (ZERP_LAYOUT_*; us alone without the line) and
    // how to switch: Alt+Shift (grp:alt_shift_toggle, the default), Super+Space
    enum Toggle { AltShift, SuperSpace };
    const QVector<int> &layouts() const { return m_layouts; }
    Toggle toggle() const { return m_toggle; }

private:
    bool parseFile(const QString &path, bool layoutsOnly = false);
    static int keyFromName(const QString &name);
    static int modsFromString(const QString &s);
    static int modOfKey(int kid);

    QVector<Bind> m_binds;
    QVector<int> m_layouts{ 0 };
    Toggle m_toggle = AltShift;
    Run m_run;
    int m_mods = 0;
    bool m_alone[256] = {};       // a modifier pressed with nothing after it (yet)
    int m_active[256];            // a press binding's index while its key is down, -1
    bool m_swallow[256] = {};
public:
    KeyBinds() { for (int &a : m_active) a = -1; }
};
