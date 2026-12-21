#pragma once
#include <string>

// WinUSB self-install for the cable (self-contained). Binds winusb.sys to the
// cable's data interface so the EasyConnect tools can open it.
namespace drv {

bool isElevated();
int  relaunchElevated(const wchar_t* arg); // child exit code, -1 on failure

// Generate + self-sign a WinUSB package and bind it. mi = composite interface
// index to target (-1 = auto / sole interface).
bool install(std::wstring* log, std::wstring* err, int mi = -1);
bool uninstall(std::wstring* log, std::wstring* err);

// Handles "install"/"uninstall" (sub-command or --install/--uninstall, plus
// --mi N). Returns an exit code, or -2 if the args request neither (carry on).
int  handleCli(int argc, wchar_t** argv);

} // namespace drv
