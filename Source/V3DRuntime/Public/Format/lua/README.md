# Lua 5.5 Embedded Runtime Layout

The embedded **Lua 5.5** runtime is split across Unreal Engine's standard `Public/` and `Private/` directories:

- **`Public/Format/lua/`** (this directory): Official public Lua API headers only (`lua.h`, `luaconf.h`, `lualib.h`, `lauxlib.h`, `lua.hpp`).
- **`Private/Format/lua/`**: All Lua 5.5 C library implementation files (`*.c`) and internal headers (`lapi.h`, `lstate.h`, `lobject.h`, etc.).

`V3DRuntime.Build.cs` automatically detects `Public/Format/lua/lua.h` and `Private/Format/lua/lapi.c`, enables `WITH_V3D_LUA=1`, exposes `Public/Format/lua/` publicly and `Private/Format/lua/` privately, and compiles the Lua 5.5 C runtime directly with Unreal Build Tool (UBT).

## Required files
- **Public (`Public/Format/lua/`)**: `lua.h`, `luaconf.h`, `lualib.h`, `lauxlib.h`, `lua.hpp`.
- **Private (`Private/Format/lua/`)**: All core Lua 5.5 `.c` library files (`lapi.c`, `lauxlib.c`, `lbaselib.c`, `lcode.c`, `lcorolib.c`, `lctype.c`, `ldblib.c`, `ldebug.c`, `ldo.c`, `ldump.c`, `lfunc.c`, `lgc.c`, `linit.c`, `liolib.c`, `llex.c`, `lmathlib.c`, `lmem.c`, `loadlib.c`, `lobject.c`, `lopcodes.c`, `loslib.c`, `lparser.c`, `lstate.c`, `lstring.c`, `lstrlib.c`, `ltable.c`, `ltablib.c`, `ltm.c`, `lundump.c`, `lutf8lib.c`, `lvm.c`, `lzio.c`) plus all remaining internal `*.h` headers.

## Files to EXCLUDE
Do **NOT** copy these standalone CLI/amalgamation files into either folder (they define `main()` or duplicate symbols):
- `lua.c`
- `luac.c`
- `onelua.c`
