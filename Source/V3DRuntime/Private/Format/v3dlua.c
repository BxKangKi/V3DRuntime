/*
 * Copyright (c) 2026 BxKangKi. SPDX-License-Identifier: MIT
 *
 * V3D Lua ("v3dlua.c") - Standard Lua 5.5 API catalog & vector math implementation (Pure C11).
 */

#ifndef V3D_BUILDING_CORE
#  define V3D_BUILDING_CORE 1
#endif
#include "v3dlua.h"

#include <math.h>

double v3dlua_vec3_length(v3d_dvec3 v) {
    return sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
}

v3d_dvec3 v3dlua_vec3_normalize(v3d_dvec3 v) {
    const double len = v3dlua_vec3_length(v);
    if (!(len > 1e-12)) {
        const v3d_dvec3 zero = {0.0, 0.0, 0.0};
        return zero;
    }
    const double inv = 1.0 / len;
    const v3d_dvec3 res = {v.x * inv, v.y * inv, v.z * inv};
    return res;
}

double v3dlua_vec3_dot(v3d_dvec3 a, v3d_dvec3 b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

v3d_dvec3 v3dlua_vec3_cross(v3d_dvec3 a, v3d_dvec3 b) {
    const v3d_dvec3 res = {
        a.y * b.z - a.z * b.y,
        a.z * b.x - a.x * b.z,
        a.x * b.y - a.y * b.x
    };
    return res;
}

double v3dlua_vec3_distance(v3d_dvec3 a, v3d_dvec3 b) {
    const double dx = a.x - b.x;
    const double dy = a.y - b.y;
    const double dz = a.z - b.z;
    return sqrt(dx * dx + dy * dy + dz * dz);
}

const v3dlua_api_entry_spec* v3dlua_standard_api_catalog(size_t* out_count) {
    static const v3dlua_api_entry_spec catalog[] = {
        {"", V3DLUA_GLOBAL_MODEL, "model(glbName, meshName) -> Model|nil", "Find or bind a V3D model handle by GLB and mesh name"},
        {"", V3DLUA_GLOBAL_VEC3, "vec3(x, y, z) -> Vec3", "Construct a 3D vector with arithmetic and math methods"},
        {"", V3DLUA_GLOBAL_EXPOSE, "expose(name, fn)", "Expose a Lua function for command or external invocation"},
        {"model", "Start", "function Model:Start()", "Lifecycle method called when a returned model starts"},
        {"model", "Tick", "function Model:Tick(dt)", "Lifecycle method called each frame on a returned model"},
        {"model", "Destroy", "function Model:Destroy()", "Lifecycle method called when a returned model is destroyed"},
        {"model", "System", "model.System()", "Returns the global always-alive meshless system model (no transform, non-deletable)"},
        {"", "require", "require(moduleName)", "Loads and caches a Lua module from the project scripts directory"},
        {"parallel", "forChunks", "parallel.forChunks(source, count, [arg])", "Executes independent Lua worker states in parallel via C++ thread pool"},
        {"parallel", "distanceBatch", "parallel.distanceBatch(positions, origin)", "Computes Euclidean distances in parallel in C++"},
        {"parallel", "raycastBatch", "parallel.raycastBatch(origins, dirs, maxDist)", "Performs batch raycasts using C++ parallel helpers"},
        {"parallel", "threadCount", "parallel.threadCount()", "Returns available C++ worker thread count"},
        {"", V3DLUA_GLOBAL_ON_EVENT, "on_event(name, fn)", "Subscribe to a named custom world event"},
        {"", V3DLUA_GLOBAL_PRINT, "print(...)", "Log formatted output to the host runtime"},
        {"Model.transform", "translate", "m.transform.translate(x, y, z)", "Set absolute world position"},
        {"Model.transform", "move", "m.transform.move(dx, dy, dz)", "Apply relative position offset"},
        {"Model.transform", "getPosition", "m.transform.getPosition() -> x, y, z", "Read world position"},
        {"Model.transform", "setRotation", "m.transform.setRotation(p, y, r)", "Set rotation in degrees"},
        {"Model.transform", "rotate", "m.transform.rotate(dp, dy, dr)", "Apply relative rotation in degrees"},
        {"Model.transform", "getRotation", "m.transform.getRotation() -> p, y, r", "Read rotation in degrees"},
        {"Model.transform", "setScale", "m.transform.setScale(sx, sy, sz)", "Set 3D or uniform scale"},
        {"Model.transform", "getScale", "m.transform.getScale() -> sx, sy, sz", "Read 3D scale"},
        {"Model.transform", "getForward", "m.transform.getForward() -> fx, fy, fz", "Read forward direction vector"},
        {"Model.transform", "lookAt", "m.transform.lookAt(tx, ty, tz)", "Orient model toward a target point"},
        {"Model.physics", "setEnabled", "m.physics.setEnabled(bool)", "Enable or disable physics simulation"},
        {"Model.physics", "addImpulse", "m.physics.addImpulse(ix, iy, iz)", "Apply linear impulse"},
        {"Model.physics", "setVelocity", "m.physics.setVelocity(vx, vy, vz)", "Set linear velocity"},
        {"Model.physics", "getVelocity", "m.physics.getVelocity() -> vx, vy, vz", "Read linear velocity"},
        {"Model.physics", "setCollision", "m.physics.setCollision(bool)", "Toggle collision response"},
        {"Model.physics", "getCollision", "m.physics.getCollision() -> bool", "Query collision state"},
        {"Model.material", "set", "m.material.set(slot, ref)", "Assign material reference to slot"},
        {"Model.material", "setScalar", "m.material.setScalar(slot, param, val)", "Set scalar material parameter"},
        {"Model.material", "setColor", "m.material.setColor(slot, param, r, g, b, a)", "Set RGBA color material parameter"},
        {"Model.anim", "play", "m.anim.play(name, loop, rate)", "Play named animation"},
        {"Model.anim", "stop", "m.anim.stop()", "Stop active animation"},
        {"Model.anim", "setRate", "m.anim.setRate(rate)", "Adjust animation playback rate"},
        {"Model", "exists", "m.exists() -> bool", "Check if model handle is still valid"},
        {"Model", "setVisible", "m.setVisible(bool)", "Toggle model visibility"},
        {"Model", "isVisible", "m.isVisible() -> bool", "Query model visibility"},
        {"Model", "spawn", "m.spawn(pos, rot, scale) -> Model|nil", "Spawn a duplicate model instance"},
        {"Model", "destroy", "m.destroy() -> bool", "Destroy this model instance"},
        {"Model", "onTick", "m.onTick(fn)", "Register per-model tick callback"},
        {"Model", "onInteract", "m.onInteract(fn)", "Register interaction callback"},
        {"Model", "onEnter", "m.onEnter(fn)", "Register overlap enter callback"},
        {"Model", "onExit", "m.onExit(fn)", "Register overlap exit callback"},
        {V3DLUA_MOD_PLAYER, "getPosition", "player.getPosition() -> x, y, z", "Read player world position"},
        {V3DLUA_MOD_PLAYER, "setPosition", "player.setPosition(x, y, z)", "Teleport player to position"},
        {V3DLUA_MOD_PLAYER, "getRotation", "player.getRotation() -> p, y, r", "Read player rotation in degrees"},
        {V3DLUA_MOD_PLAYER, "setRotation", "player.setRotation(p, y, r)", "Set player rotation in degrees"},
        {V3DLUA_MOD_PLAYER, "getForward", "player.getForward() -> fx, fy, fz", "Read player forward vector"},
        {V3DLUA_MOD_PLAYER, "getVelocity", "player.getVelocity() -> vx, vy, vz", "Read player velocity"},
        {V3DLUA_MOD_PLAYER, "addImpulse", "player.addImpulse(ix, iy, iz)", "Apply impulse to player"},
        {V3DLUA_MOD_WORLD, "getTime", "world.getTime() -> seconds", "Read elapsed world simulation time"},
        {V3DLUA_MOD_WORLD, "getTimeOfDay", "world.getTimeOfDay() -> hours", "Read time of day (0..24)"},
        {V3DLUA_MOD_WORLD, "setTimeOfDay", "world.setTimeOfDay(hours)", "Set time of day (0..24)"},
        {V3DLUA_MOD_WORLD, "setWeather", "world.setWeather(name, intensity)", "Change weather state"},
        {V3DLUA_MOD_WORLD, "setTimeScale", "world.setTimeScale(scale)", "Adjust simulation time dilation"},
        {V3DLUA_MOD_WORLD, "emit", "world.emit(eventName)", "Dispatch a custom world event"},
        {V3DLUA_MOD_WORLD, "raycast", "world.raycast(origin, dir, maxDist) -> Hit|nil", "Cast a ray in the world"},
        {V3DLUA_MOD_WORLD, "spawn", "world.spawn(name, assetRef, pos, rot, scale)", "Spawn a named scripted object"},
        {V3DLUA_MOD_WORLD, "destroy", "world.destroy(name)", "Destroy a named scripted object"},
        {V3DLUA_MOD_SOUND, "play", "sound.play(name, pos)", "Play a 3D spatialized sound"},
        {V3DLUA_MOD_SOUND, "play2D", "sound.play2D(name, volume, pitch)", "Play a 2D non-spatialized sound"},
        {V3DLUA_MOD_INPUT, "isKeyDown", "input.isKeyDown(key) -> bool", "Check whether key is currently held"},
        {V3DLUA_MOD_INPUT, "isKeyPressed", "input.isKeyPressed(key) -> bool", "Check whether key was pressed this frame"},
        {V3DLUA_MOD_HUD, "showMessage", "hud.showMessage(text, duration)", "Show a transient HUD toast"},
        {V3DLUA_MOD_HUD, "setText", "hud.setText(key, text)", "Set a persistent HUD text slot"},
        {V3DLUA_MOD_HUD, "clearText", "hud.clearText(key)", "Clear a HUD text slot"},
        {V3DLUA_MOD_HUD, "setBar", "hud.setBar(key, value, max, label)", "Update a HUD progress bar"},
        {V3DLUA_MOD_CHAT, "send", "chat.send(text)", "Broadcast a message to in-game chat"},
        {V3DLUA_MOD_STATE, "setNumber", "state.setNumber(key, value)", "Store a shared numeric state value"},
        {V3DLUA_MOD_STATE, "getNumber", "state.getNumber(key, default) -> number", "Read a shared numeric state value"},
        {V3DLUA_MOD_STATE, "setString", "state.setString(key, value)", "Store a shared string state value"},
        {V3DLUA_MOD_STATE, "getString", "state.getString(key, default) -> string", "Read a shared string state value"},
        {V3DLUA_MOD_STATE, "setBool", "state.setBool(key, value)", "Store a shared boolean state value"},
        {V3DLUA_MOD_STATE, "getBool", "state.getBool(key, default) -> bool", "Read a shared boolean state value"},
        {V3DLUA_MOD_STATE, "has", "state.has(key) -> bool", "Check if a shared state key exists"},
        {V3DLUA_MOD_STATE, "clear", "state.clear(key)", "Remove a shared state key"},
        {V3DLUA_MOD_STATE, "clearAll", "state.clearAll()", "Clear all shared state keys"},
        {V3DLUA_MOD_TIMER, "after", "timer.after(seconds, fn) -> id", "Schedule a one-shot callback"},
        {V3DLUA_MOD_TIMER, "every", "timer.every(seconds, fn) -> id", "Schedule a repeating callback"},
        {V3DLUA_MOD_TIMER, "cancel", "timer.cancel(id) -> bool", "Cancel a scheduled timer"}
    };
    if (out_count) *out_count = sizeof(catalog) / sizeof(catalog[0]);
    return catalog;
}
