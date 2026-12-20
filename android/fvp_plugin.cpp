/*
 * Copyright (c) 2023-2026 WangBin <wbsecg1 at gmail.com>
 * AI participated
 */
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#include <jni.h>
#include <android/native_window_jni.h>
#include <android/log.h>
#include <vulkan/vulkan.h> // before any mdk header
#include <mdk/Player.h>
#include <mdk/MediaInfo.h>
#include <cassert>
#include <unordered_map>
#include <unordered_set>
#include <iostream>
#include <mutex>
#include <sys/system_properties.h>

using namespace std;

class TexturePlayer final : public mdk::Player
{
public:
    TexturePlayer(jlong handle)
        : mdk::Player(reinterpret_cast<mdkPlayerAPI*>(handle))
        , handle(handle)
    {
    }

    const jlong handle; // the Dart-owned mdkPlayerAPI*; not owned here

    int width = 0;
    int height = 0;
    jobject surface = nullptr;
    void* vo_opaque = nullptr; // can change by TextureRegistry.SurfaceProducer.Callback
    bool directSurface = false; // decoder renders into the surface, no GL renderer
private:
};

static unordered_map<int64_t, shared_ptr<TexturePlayer>> players;
// Which player each platform view was given, kept after its surface is
// released. Once that player is deleted the view is dead: a SurfaceView can
// still get surfaceCreated later (app back from background) and must not
// bind the freed player.
static unordered_map<int64_t, jlong> viewPlayers;
// View ids are reused: a view is dead only for the player it was given.
static unordered_map<int64_t, jlong> deadViews;
// nativeSetSurface runs on the Android main thread, player deletion on Dart's.
static mutex playersMutex;

// Detaches a surface binding from its player. In direct-surface mode the codec
// is released BEFORE the surface dies, or it wedges (dequeue -10000) and the
// stream is marked decode-error, so the next surface never shows a frame.
// Empty list, not a surface-less re-open: that costs ~600ms of codec restart
// and pipeline re-prime, here on the UI thread.
static void releaseSurface(JNIEnv *env, TexturePlayer& player)
{
    auto s = player.surface;
    if (player.directSurface) {
        player.setDecoders(mdk::MediaType::Video, {});
    }
    player.updateNativeSurface(nullptr);
    player.surface = nullptr;
    if (s && env) {
        env->DeleteGlobalRef(s);
    }
}


extern "C" {

JNIEXPORT jint JNI_OnLoad(JavaVM *vm, void *reserved) {
    clog << "JNI_OnLoad" << endl;
    mdk::javaVM(vm);
    mdk::SetGlobalOption("profiler.gpu", 1);

    JNIEnv *env = nullptr;
    if (vm->GetEnv((void **) &env, JNI_VERSION_1_4) != JNI_OK || !env) {
        clog << "GetEnv for JNI_VERSION_1_4 failed" << endl;
        return -1;
    }

    return JNI_VERSION_1_4;
}

void JNI_OnUnload(JavaVM *vm, void *reserved) {
    clog << "JNI_OnUnload" << endl;
}
}

extern "C"
JNIEXPORT void JNICALL
Java_com_mediadevkit_fvp_FvpPlugin_nativeViewCreated(JNIEnv *env, jclass clazz, jlong tex_id) {
    lock_guard<mutex> lock(playersMutex);
    deadViews.erase(tex_id);
}

extern "C"
JNIEXPORT void JNICALL
Java_com_mediadevkit_fvp_FvpPlugin_nativeSetSurface(JNIEnv *env, jobject thiz, jlong player_handle,
                                                    jlong tex_id, jobject surface, jint w, jint h, jboolean tunnel, jboolean vulkan) {
    lock_guard<mutex> lock(playersMutex);
    if (!player_handle || !surface) {
        if (auto it = players.find(tex_id); it != players.end()) {
            releaseSurface(env, *it->second);
            players.erase(it);
        } else {
            clog << "player not found(already removed?) for textureId " + std::to_string(tex_id) + " surface " + std::to_string((intptr_t)surface) << endl;
        }
        return;
    }
    if (auto dead = deadViews.find(tex_id); dead != deadViews.end()) {
        if (dead->second == player_handle) {
            clog << "player of view " + std::to_string(tex_id) + " was deleted, surface ignored" << endl;
            return;
        }
        deadViews.erase(dead);
    }
    assert(surface && "null surface");
    viewPlayers[tex_id] = player_handle;
    auto player = make_shared<TexturePlayer>(player_handle);
    clog << __func__ << endl;
    if (tunnel) {
        // MediaCodec writes into the surface's buffer queue itself: no GL
        // renderer, no EGLConfig, no GPU copy. image=0 drops the AImageReader
        // readback path; dv=1 is needed for Dolby Vision profile 5 on older
        // SDKs. The surface only exists after prepare(), so setDecoders is
        // what forces the re-open that makes it take effect.
        player->surface = env->NewGlobalRef(surface);
        player->directSurface = true;
        player->setDecoders(mdk::MediaType::Video,
            {"AMediaCodec:dv=1:image=0:surface=" + std::to_string((intptr_t)player->surface)});
    } else {
        player->surface = env->NewGlobalRef(surface);
        if (vulkan) {
            mdk::VulkanRenderAPI api{};
            player->setRenderAPI(&api, player->surface);
        }
        player->updateNativeSurface(player->surface, w, h);
        player->vo_opaque = player->surface;
    }
    player->width = w;
    player->height = h;
    players[tex_id] = player;
}

extern "C"
JNIEXPORT void JNICALL
Java_com_mediadevkit_fvp_FvpPlugin_nativeSetSurfaceSize(JNIEnv *env, jobject thiz, jlong tex_id,
                                                        jint w, jint h) {
    lock_guard<mutex> lock(playersMutex);
    auto it = players.find(tex_id);
    if (it == players.end()) {
        return;
    }
    auto& player = it->second;
    player->width = w;
    player->height = h;
    // Only the GL renderer draws at the surface size; with tunnel the decoder
    // owns the geometry and the compositor scales its layer.
    if (!player->directSurface && player->surface) {
        player->updateNativeSurface(player->surface, w, h);
    }
}

extern "C"
JNIEXPORT bool JNICALL
MdkIsEmulator()
{
    // run getprop to see all properties
    char v[PROP_VALUE_MAX+1];
    __system_property_get("ro.kernel.qemu", v);
    if (atoi(v) == 1)
        return true;
    __system_property_get("ro.boot.qemu", v);
    if (atoi(v) == 1)
        return true;
    __system_property_get("ro.product.board", v);
    if (strstr(v, "goldfish"))
        return true;
    __system_property_get("ro.hardware.egl", v);
    if (strstr(v, "emulation"))
        return true;
    __system_property_get("ro.hardware", v);
    if (strstr(v, "ranchu"))
        return true;
    __system_property_get("ro.build.characteristics", v);
    if (strstr(v, "emulator"))
        return true;
    return false;
}

// Called by the Dart player right before it deletes the mdkPlayerAPI. A
// platform view's binding otherwise outlives the player: a SurfaceView torn
// down after the deletion reached the freed player from surfaceDestroyed
// (SIGSEGV). Releasing here also frees the codec while its surface is alive.
extern "C"
JNIEXPORT void JNICALL
MdkReleasePlayerSurfaces(int64_t player_handle)
{
    lock_guard<mutex> lock(playersMutex);
    auto vm = static_cast<JavaVM *>(mdk::javaVM(nullptr));
    JNIEnv *env = nullptr;
    bool attached = false;
    if (vm && vm->GetEnv((void **) &env, JNI_VERSION_1_4) == JNI_EDETACHED) {
        attached = vm->AttachCurrentThread(&env, nullptr) == JNI_OK;
    }
    for (auto it = viewPlayers.begin(); it != viewPlayers.end();) {
        if (it->second != player_handle) {
            ++it;
            continue;
        }
        deadViews[it->first] = player_handle;
        it = viewPlayers.erase(it);
    }
    for (auto it = players.begin(); it != players.end();) {
        if (it->second->handle != player_handle) {
            ++it;
            continue;
        }
        releaseSurface(env, *it->second);
        it = players.erase(it);
    }
    if (attached) {
        vm->DetachCurrentThread();
    }
}

extern "C"
JNIEXPORT void* JNICALL
MdkGetPlayerVid(int64_t tex_id)
{
    lock_guard<mutex> lock(playersMutex);
    if (tex_id < 0)
        return nullptr;
    if (const auto it = players.find(tex_id); it != players.end()) {
        const auto& player = it->second;
        return player->vo_opaque;
    }
    return nullptr;
}