// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#pragma once

#ifndef WITH_V3D_LUA
#define WITH_V3D_LUA 0
#endif

#if WITH_V3D_LUA

#include "HAL/Platform.h"

THIRD_PARTY_INCLUDES_START
extern "C"
{
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
}
THIRD_PARTY_INCLUDES_END

#else

struct lua_State;

#endif
