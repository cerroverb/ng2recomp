// ng2 - Ninja Gaiden II static recompilation
//
// The window's icon: the packaged one (packaging/windows/ng2.ico, drawn by
// tools/make_icon.py from the README banner), built into the program, so the
// window has it however the game was started (app_icon.cpp).

#pragma once

namespace rex::ui {
class WindowedAppContext;
}

namespace ng2::app_icon {

// Sets it on the game's window, through the UI thread.
void Start(rex::ui::WindowedAppContext* app_context);

}  // namespace ng2::app_icon
