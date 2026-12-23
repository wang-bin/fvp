/*
 * Copyright (c) 2026 WangBin <wbsecg1 at gmail.com>
 * AI participated
 */
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#include "include/fvp/fvp_plugin.h"
#include <napi/native_api.h>
#include <native_window/external_window.h>
#include <rawfile/raw_file_manager.h>
#include <vulkan/vulkan.h> // before any mdk header
#include <mdk/Player.h>
#include <iostream>
#include <unordered_map>

using namespace std;

class TexturePlayer final : public mdk::Player {
public:
    explicit TexturePlayer(int64_t handle)
        : mdk::Player(reinterpret_cast<mdkPlayerAPI*>(handle))
    {}

    int width = 0;
    int height = 0;
    OHNativeWindow* window = nullptr;
    bool vulkan = false;
    int64_t handle = 0;
};

static unordered_map<int64_t, shared_ptr<TexturePlayer>> players;

static shared_ptr<TexturePlayer> FindPlayer(int64_t texId, int64_t handle)
{
    if (auto it = players.find(texId); it != players.end()) {
        return it->second;
    }
    if (handle) {
        for ([[maybe_unused]] auto& [id, player] : players) {
            if (player->handle == handle) {
                return player;
            }
        }
    }
    return nullptr;
}

// Same sequence as mdk-android MDKPlayerJNI ApplySurface: drop the current
// surface, select Vulkan or GL, then attach again.
static void ApplySurface(TexturePlayer& player, bool destroySurface = false)
{
    if (!player.window) {
        return;
    }
    if (destroySurface) {
        player.updateNativeSurface(nullptr, 0, 0);
    }
    if (player.vulkan) {
        player.setProperty("video.decoder", "surface=1"); // Import decoder OH_NativeBuffers into Vulkan.
        mdk::VulkanRenderAPI api{};
        player.setRenderAPI(&api, player.window);
    } else {
        mdk::GLRenderAPI api{};
        player.setRenderAPI(&api, player.window);
    }
    player.updateNativeSurface(player.window, player.width, player.height);
}

// nativeSetSurface(playerHandle: number, texId: number, surfaceId: number, w: number, h: number, vulkan: boolean): void
static napi_value NativeSetSurface(napi_env env, napi_callback_info info)
{
    size_t argc = 6;
    napi_value args[6];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    int64_t playerHandle = 0;
    napi_get_value_int64(env, args[0], &playerHandle);

    int64_t texId = 0;
    napi_get_value_int64(env, args[1], &texId);

    int64_t surfaceId = 0;
    napi_get_value_int64(env, args[2], &surfaceId);

    int32_t w = 0, h = 0;
    napi_get_value_int32(env, args[3], &w);
    napi_get_value_int32(env, args[4], &h);

    bool vulkan = false;
    if (argc > 5)
        napi_get_value_bool(env, args[5], &vulkan);

    if (!playerHandle || !surfaceId) {
        if (auto it = players.find(texId); it != players.end()) {
            auto& player = it->second;
            player->updateNativeSurface(nullptr);
            if (player->window) {
                OH_NativeWindow_DestroyNativeWindow(player->window);
                player->window = nullptr;
            }
            players.erase(it);
        } else {
            clog << "FvpPlugin: player not found (already removed?) for texId " << texId << endl;
        }
        return nullptr;
    }

    auto player = make_shared<TexturePlayer>(playerHandle);
    player->handle = playerHandle;
    player->vulkan = vulkan;
    player->width = w;
    player->height = h;

    OHNativeWindow* window = nullptr;
    int32_t ret = OH_NativeWindow_CreateNativeWindowFromSurfaceId(static_cast<uint64_t>(surfaceId), &window);
    if (ret != 0 || !window) {
        clog << "FvpPlugin: OH_NativeWindow_CreateNativeWindowFromSurfaceId failed: " << ret << endl;
        return nullptr;
    }

    player->window = window;
    ApplySurface(*player);
    players[texId] = player;

    return nullptr;
}

// nativeSetVulkan(texId: number, playerHandle: number, vulkan: boolean): void
static napi_value NativeSetVulkan(napi_env env, napi_callback_info info)
{
    size_t argc = 3;
    napi_value args[3];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    int64_t texId = 0;
    napi_get_value_int64(env, args[0], &texId);

    int64_t playerHandle = 0;
    napi_get_value_int64(env, args[1], &playerHandle);

    bool vulkan = false;
    if (argc > 2)
        napi_get_value_bool(env, args[2], &vulkan);

    if (auto player = FindPlayer(texId, playerHandle)) {
        if (player->vulkan == vulkan) {
            return nullptr;
        }
        player->vulkan = vulkan;
        if (player->window) {
            ApplySurface(*player, true);
        }
    } else {
        clog << "FvpPlugin: player not found for SetVulkan texId " << texId << endl;
    }
    return nullptr;
}

// nativeSetResourceManager(resourceManager: object): void
// Converts an OHOS ResourceManager object to native pointer and passes it to MDK.
static napi_value NativeSetResourceManager(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    NativeResourceManager* nativeRm = OH_ResourceManager_InitNativeResourceManager(env, args[0]);
    if (nativeRm) {
        mdk::SetGlobalOption("resourceManager", nativeRm);
    }
    return nullptr;
}

static napi_value Init(napi_env env, napi_value exports)
{
    napi_property_descriptor desc[] = {
        { "nativeSetSurface", nullptr, NativeSetSurface, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "nativeSetVulkan", nullptr, NativeSetVulkan, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "nativeSetResourceManager", nullptr, NativeSetResourceManager, nullptr, nullptr, nullptr, napi_default, nullptr },
    };
    napi_define_properties(env, exports, sizeof(desc) / sizeof(desc[0]), desc);

    return exports;
}

NAPI_MODULE(fvp, Init)

extern "C" bool MdkIsEmulator()
{
    return false;
}

extern "C" void* MdkGetPlayerVid(int64_t tex_id)
{
    if (tex_id < 0)
        return nullptr;
    if (const auto it = players.find(tex_id); it != players.end()) {
        return it->second->window;
    }
    return nullptr;
}
