#include "runtime/cpu_context.h"
#include <iostream>

using namespace nwii::runtime;

// Native WiiConnect24. The console service behind it (mail, downloads, the
// Mario Kart Channel feeds) does not exist on Android, so the library entry
// points used by the game report success without touching NAND or IOS.
extern "C" {

void NWC24OpenLibNative(CPUContext& ctx) {
    std::cout << "[WC24] OpenLib (native)" << std::endl;
    ctx.gpr[3] = 0;
}

void NWC24CloseLibNative(CPUContext& ctx) {
    std::cout << "[WC24] CloseLib (native)" << std::endl;
    ctx.gpr[3] = 0;
}

}

extern "C" {

// Game-level WiiConnect24 helpers (Mario Kart Channel files and download
// tasks) that only report success: there is no channel data to manage.
void NativeReturnZero(CPUContext& ctx) {
    std::cout << "[WC24] native no-op at lr=0x" << std::hex << ctx.lr << std::dec << std::endl;
    ctx.gpr[3] = 0;
}

}
