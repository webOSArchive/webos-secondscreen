#pragma once
/* Touch/key → SendInput. Coordinates arrive in the TouchPad's 1024×768
 * space; map through the letterbox rect back to the captured display's
 * place on the virtual desktop.
 *
 * webOS SDL quirk (PROTOCOL.md): a `move` arrives immediately before
 * every `down` — moves are position-only, press/release happen strictly
 * on down/up, so the quirk is harmless here. */
#include <windows.h>

#include <functional>

class Injector {
public:
    /// displayRect: the captured display's current desktop rect, looked up
    /// per event — the user can rearrange monitors mid-session.
    Injector(std::function<RECT()> displayRect, bool dryRun);

    void touch(int finger, int action, int x, int y);
    void key(int sym, bool down);

private:
    POINT map(int x, int y) const;
    void move(POINT p);
    void button(POINT p, bool down);

    std::function<RECT()> displayRect_;
    bool dryRun_;
    bool buttonDown_ = false;
    ULONGLONG lastDownMs_ = 0;
    POINT lastDownPos_{};
    bool anchored_ = false;  // this press snapped onto the previous tap
};
