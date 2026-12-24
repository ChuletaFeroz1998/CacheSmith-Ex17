// The process that compiles the shaders of a DirectX 9 game. It is copied under the game's exe name next to DXVK's d3d9.dll,
// and is built for 32 and 64 bits, as DXVK has to be the same one that the game uses.
#include "dx9.h"
int wmain(int argc, wchar_t** argv) {
    if (argc < 4) return 1;
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    return dx9::child(_wtoi(argv[1]), _wtoi(argv[2]), argv[3]);
}
