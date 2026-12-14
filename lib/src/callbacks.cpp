// Copyright 2022-2026 Wang Bin. All rights reserved.
// AI participated
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "mdk/Player.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <iostream>
#include <thread>
#include "dart_api_types.h"
#include "callbacks.h"
#if __has_include("version.h")
#include "version.h"
#endif

using namespace std;

class Player final: public mdk::Player
{
public:
    struct CallbackState {
        mutex mtx;
        condition_variable cv;
        bool closing = false;
        int active = 0;
    };

    class CallbackGuard final {
    public:
        CallbackGuard(const weak_ptr<Player>& wp, const shared_ptr<CallbackState>& state)
            : state_(state)
        {
            {
                const scoped_lock lock(state_->mtx);
                if (state_->closing)
                    return;
                ++state_->active;
                active_ = true;
            }
            player_ = wp.lock();
            if (!player_)
                finish();
        }

        CallbackGuard(const CallbackGuard&) = delete;
        CallbackGuard& operator=(const CallbackGuard&) = delete;

        ~CallbackGuard() { finish(); }

        explicit operator bool() const { return bool(player_); }
        Player* get() const { return player_.get(); }

    private:
        void finish() {
            if (!active_)
                return;
            player_.reset(); // release the wrapper before shutdown observes zero active callbacks
            const scoped_lock lock(state_->mtx);
            if (--state_->active == 0)
                state_->cv.notify_all();
            active_ = false;
        }

        shared_ptr<CallbackState> state_;
        shared_ptr<Player> player_;
        bool active_ = false;
    };

    Player(int64_t handle)
        : mdk::Player(reinterpret_cast<mdkPlayerAPI*>(handle))
    {
    }

    void stopCallbacks() {
        const auto state = callbackState;
        // Close admission before draining so no new callback can retain this non-owning Player wrapper.
        {
            const scoped_lock lock(state->mtx);
            state->closing = true;
        }
        callbackTypes.store(0, memory_order::release);
        stopReplies();
        unique_lock lock(state->mtx);
        state->cv.wait(lock, [&]{ return state->active == 0; });
    }

    // Lets the callbacks that wait for a dart reply return without one.
    void stopReplies() {
        for (auto& value : reply)
            value.store(false, memory_order::release);
        for (int i = 0; i < (int)CallbackType::Count; ++i) {
            const scoped_lock lock(mtx[i]);
            data[i] = {};
            dataReady[i] = true;
            cv[i].notify_all();
        }
    }

    shared_ptr<CallbackState> callbackState = make_shared<CallbackState>();
    atomic<int> callbackTypes = 0;
    atomic<bool> reply[int(CallbackType::Count)]{};
    bool dataReady[int(CallbackType::Count)] = {};
    CallbackReply data[int(CallbackType::Count)];
    mutex mtx[int(CallbackType::Count)];
    condition_variable cv[int(CallbackType::Count)];

    mdk::State oldState = mdk::State::Stopped;

    // MDK's audio decoder threads that have started and not exited, counted from "thread.audio" events.
    mutex audioThreadMutex;
    condition_variable audioThreadCv;
    int audioThreads = 0;
};

static unordered_map<int64_t, shared_ptr<Player>> players;

// global callbacks
static atomic<int> gCallbackTypes = 0;

#ifdef _WIN32
// The Windows plugin is destroyed before FlutterEngineShutdown. Close
// admission and drain posts from MDK threads before the last engine stops.
static mutex dartPostMutex;
static condition_variable dartPostCv;
static mutex pluginLifecycleMutex;
static bool dartPostEnabled = false;
static uint64_t dartPostGeneration = 0;
static int activeDartPosts = 0;
static int activeWindowsPlugins = 0;

static uint64_t currentDartPostGeneration()
{
    const scoped_lock lock(dartPostMutex);
    return dartPostGeneration;
}

static bool postToDart(Dart_PostCObject post, Dart_Port port,
                       Dart_CObject* message, uint64_t generation)
{
    {
        const scoped_lock lock(dartPostMutex);
        if (!dartPostEnabled || generation != dartPostGeneration)
            return false;
        ++activeDartPosts;
    }
    const bool posted = post(port, message);
    {
        const scoped_lock lock(dartPostMutex);
        if (--activeDartPosts == 0)
            dartPostCv.notify_all();
    }
    return posted;
}
#else
static uint64_t currentDartPostGeneration() { return 0; }

static bool postToDart(Dart_PostCObject post, Dart_Port port,
                       Dart_CObject* message, uint64_t)
{
    return post(port, message);
}
#endif

FVP_EXPORT
#if (__clang__ + 0)
__attribute__((disable_tail_calls))
//[[clang::disable_tail_calls]] // msvc: C5030 + C2220. clang 15: can not mix gnu and c++ attributes
#endif
void MdkSetKey(const char* key)
{
    if (!key)
        return;
    mdk::SetGlobalOption("MDK_KEY", key);
}

FVP_EXPORT void MdkCallbacksRegisterPort(int64_t handle, void* post_c_object, int64_t send_port)
{
    const auto postCObject = reinterpret_cast<bool(*)(Dart_Port, Dart_CObject*)>(post_c_object);
    const auto postGeneration = currentDartPostGeneration();
    if (!handle) { // global callbacks
        mdk::setLogHandler([=](mdk::LogLevel level, const char* logMsg){
            const auto type = int(CallbackType::Log);
            if (!(gCallbackTypes & (1 << type)))
                return;
            Dart_CObject t{
                .type = Dart_CObject_kInt64,
                .value = {
                    .as_int64 = type,
                }
            };
            Dart_CObject lv{
                .type = Dart_CObject_kInt64,
                .value = {
                    .as_int64 = (int64_t)level,
                }
            };
            Dart_CObject txt{
                .type = Dart_CObject_kString,
                .value = {
                    .as_string = logMsg,
                }
            };
            Dart_CObject* arr[] = { &t, &lv, &txt };
            Dart_CObject msg {
                .type = Dart_CObject_kArray,
                .value = {
                    .as_array = {
                        .length = std::size(arr),
                        .values = arr,
                    },
                },
            };
            if (!postToDart(postCObject, send_port, &msg, postGeneration)) {
                cout << __func__ << "postCObject error" << endl; // clog: dead log. why post error?
                return;
            }
        });
#ifdef FVP_VERSION
        clog << "fvp plugin version: " FVP_VERSION << endl;
#endif
        return;
    }
    auto player = make_shared<Player>(handle);
    players[handle] = player;
    const auto tid = this_thread::get_id();

    auto wp = weak_ptr<Player>(player);
    const auto callbackState = player->callbackState;
    player->onEvent([=](const mdk::MediaEvent& e){
        Player::CallbackGuard callback(wp, callbackState);
        if (!callback)
            return false;
        auto p = callback.get();
        if (e.category == "thread.audio") { // error 1: the thread starts, 0: it is about to exit
            const scoped_lock lock(p->audioThreadMutex);
            p->audioThreads += e.error ? 1 : -1;
            p->audioThreadCv.notify_all();
        }
        const auto type = int(CallbackType::Event);
        if (!(p->callbackTypes.load(memory_order::acquire) & (1 << type)))
            return false;
        Dart_CObject t{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = type,
            }
        };
        Dart_CObject err{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = (int64_t)e.error,
            }
        };
        Dart_CObject cat{
            .type = Dart_CObject_kString,
            .value = {
                .as_string = e.category.data(),
            }
        };
        Dart_CObject detail{
            .type = Dart_CObject_kString,
            .value = {
                .as_string = e.detail.data(),
            }
        };
        Dart_CObject* arr[] = { &t, &err, &cat, &detail };
        Dart_CObject msg {
            .type = Dart_CObject_kArray,
            .value = {
                .as_array = {
                    .length = std::size(arr),
                    .values = arr,
                },
            },
        };
        if (!postToDart(postCObject, send_port, &msg, postGeneration)) {
            clog << __func__ << __LINE__ << " postCObject error" << endl;
            return false;
        }
        return false;
    });

    player->onStateChanged([=](mdk::State s){
        Player::CallbackGuard callback(wp, callbackState);
        if (!callback)
            return;
        auto p = callback.get();
        const auto type = int(CallbackType::State);
        const auto oldValue = p->oldState;
        p->oldState = s;
        if (!(p->callbackTypes.load(memory_order::acquire) & (1 << type)))
            return;

        unique_lock lock(p->mtx[type]);
        p->dataReady[type] = false;

        Dart_CObject t{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = type,
            }
        };
        Dart_CObject v0{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = (int64_t)oldValue,
            }
        };
        Dart_CObject v1{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = (int64_t)s,
            }
        };
        Dart_CObject* arr[] = { &t, &v0, &v1 };
        Dart_CObject msg {
            .type = Dart_CObject_kArray,
            .value = {
                .as_array = {
                    .length = std::size(arr),
                    .values = arr,
                },
            }
        };
        if (!postToDart(postCObject, send_port, &msg, postGeneration)) {
            clog << __func__ << __LINE__ << " postCObject error" << endl;
            return;
        }
        if (!p->reply[type].load(memory_order::acquire))
            return;
        if (tid == this_thread::get_id()) {// FIXME: can not convert dart non-static function to native function, and dart object has no address, so func(context, args) is impossible too
            clog << "main thread. won't wait callback" << endl;
            return;
        }
        p->cv[type].wait(lock, [=]{
            return p->dataReady[type] || !(p->callbackTypes.load(memory_order::acquire) & (1 << type));
        });
    });

    player->onMediaStatus([=](mdk::MediaStatus oldValue, mdk::MediaStatus newValue){
        Player::CallbackGuard callback(wp, callbackState);
        if (!callback)
            return false;
        auto p = callback.get();
        const auto type = int(CallbackType::MediaStatus);
        if (!(p->callbackTypes.load(memory_order::acquire) & (1 << type)))
            return true;

        unique_lock lock(p->mtx[type]);
        p->dataReady[type] = false;

        Dart_CObject t{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = type,
            }
        };
        Dart_CObject v0{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = (int64_t)oldValue,
            }
        };
        Dart_CObject v1{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = (int64_t)newValue,
            }
        };
        Dart_CObject* arr[] = { &t, &v0, &v1 };
        Dart_CObject msg {
            .type = Dart_CObject_kArray,
            .value = {
                .as_array = {
                    .length = std::size(arr),
                    .values = arr,
                },
            }
        };
        if (!postToDart(postCObject, send_port, &msg, postGeneration)) {
            clog << __func__ << __LINE__ << "postCObject error" << endl;
            return true;
        }
        if (!p->reply[type].load(memory_order::acquire))
            return true;
        if (tid == this_thread::get_id()) {// FIXME: can not convert dart non-static function to native function, and dart object has no address, so func(context, args) is impossible too
            clog << "main thread. won't wait callback" << endl;
            return true;
        }
        p->cv[type].wait(lock, [=]{
            return p->dataReady[type] || !(p->callbackTypes.load(memory_order::acquire) & (1 << type));
        });
        return p->data[type].mediaStatus.ret;
    });

    player->onSubtitleText([=](double start, double end, const std::vector<std::string>& texts){
        Player::CallbackGuard callback(wp, callbackState);
        if (!callback)
            return;
        auto p = callback.get();
        const auto type = int(CallbackType::SubtitleText);
        if (!(p->callbackTypes.load(memory_order::acquire) & (1 << type)))
            return;

        Dart_CObject t{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = type,
            }
        };
        Dart_CObject v0{
            .type = Dart_CObject_kDouble,
            .value = {
                .as_double = start,
            }
        };
        Dart_CObject v1{
            .type = Dart_CObject_kDouble,
            .value = {
                .as_double = end,
            }
        };
        std::vector<Dart_CObject> textObjs;
        std::vector<Dart_CObject*> textObjPtrs;
        textObjs.reserve(texts.size());
        textObjPtrs.reserve(texts.size());
        for (const auto& s : texts) {
            Dart_CObject txt{
                .type = Dart_CObject_kString,
                .value = {
                    .as_string = s.data(),
                }
            };
            textObjs.push_back(txt);
            textObjPtrs.push_back(&textObjs.back());
        }
        Dart_CObject textArray{
            .type = Dart_CObject_kArray,
            .value = {
                .as_array = {
                    .length = (int)textObjPtrs.size(),
                    .values = textObjPtrs.data(),
                },
            }
        };
        Dart_CObject* arr[] = { &t, &v0, &v1, &textArray };
        Dart_CObject msg {
            .type = Dart_CObject_kArray,
            .value = {
                .as_array = {
                    .length = std::size(arr),
                    .values = arr,
                },
            }
        };
        if (!postToDart(postCObject, send_port, &msg, postGeneration)) {
            clog << __func__ << __LINE__ << "postCObject error" << endl;
            return;
        }
    });

}

FVP_EXPORT void MdkCallbacksUnregisterPort(int64_t handle)
{
    if (!handle) {
        mdk::setLogHandler(nullptr);
        return;
    }

    const auto it = players.find(handle);
    if (it == players.cend()) {
        return;
    }

    auto sp = it->second;
    sp->stopCallbacks();
    players.erase(it);
}

#ifdef _WIN32
FVP_EXPORT void MdkCallbacksShutdown()
{
    const scoped_lock lifecycleLock(pluginLifecycleMutex);
    bool finalPlugin = false;
    {
        unique_lock lock(dartPostMutex);
        if (--activeWindowsPlugins == 0) {
            finalPlugin = true;
            dartPostEnabled = false;
            ++dartPostGeneration;
            dartPostCv.wait(lock, [] { return activeDartPosts == 0; });
        }
    }
    if (finalPlugin) {
        // MDK may continue logging after the Flutter engine is gone.
        mdk::setLogHandler(nullptr);
        gCallbackTypes = 0;
    }
}

FVP_EXPORT void MdkCallbacksStartup()
{
    const scoped_lock lifecycleLock(pluginLifecycleMutex);
    const scoped_lock lock(dartPostMutex);
    if (activeWindowsPlugins++ == 0)
        ++dartPostGeneration;
    dartPostEnabled = true;
}
#endif

FVP_EXPORT void MdkCallbacksRegisterType(int64_t handle, int type, bool reply)
{
    if (!handle) {
        gCallbackTypes |= (1 << type);
        return;
    }

    const auto it = players.find(handle);
    if (it == players.cend()) {
        return;
    }

    auto sp = it->second;
    sp->reply[type].store(reply, memory_order::release);
    sp->callbackTypes.fetch_or(1 << type, memory_order::release);
}

FVP_EXPORT void MdkCallbacksUnregisterType(int64_t handle, int type)
{
    if (!handle) {
        gCallbackTypes &= ~(1 << type);
        return;
    }

    const auto it = players.find(handle);
    if (it == players.cend()) {
        return;
    }

    auto sp = it->second;
    sp->reply[type].store(false, memory_order::release);
    sp->callbackTypes.fetch_and(~(1 << type), memory_order::release);
    unique_lock lock(sp->mtx[type]);
    sp->data[type] = {};
    sp->dataReady[type] = true;
    sp->cv[type].notify_all();
}

FVP_EXPORT void MdkCallbacksReplyType(int64_t handle, int type, const void* data)
{
    const auto it = players.find(handle);
    if (it == players.cend()) {
        return;
    }

    auto sp = it->second;
    unique_lock lock(sp->mtx[type]);
    if (data) { // has return value or out parameters
        memcpy(&sp->data[type], data, sizeof(CallbackReply));
    }
    sp->dataReady[type] = true;
    sp->cv[type].notify_one();
}

// A dead audio output blocks the audio thread's write for good, and with it the unload: past this delay the
// teardown stops the player directly, which blocks too then, but on the teardown's own thread.
static constexpr chrono::milliseconds kUnloadTimeout{5000};

// Waits for the decoder threads to end after the media was unloaded: until the audio thread reports that it
// is about to exit, or the reader has stopped and joined its threads. False if neither happened in time.
static bool waitForUnload(const mdkPlayerAPI* api, const shared_ptr<Player>& p, bool audioRunning)
{
    const auto deadline = chrono::steady_clock::now() + kUnloadTimeout;
    for (;;) {
        if (audioRunning) {
            unique_lock lock(p->audioThreadMutex); // the event callback takes it: never held while calling into MDK
            if (p->audioThreadCv.wait_for(lock, chrono::milliseconds(5), [&] { return p->audioThreads <= 0; }))
                return true;
        } else {
            this_thread::sleep_for(chrono::milliseconds(5));
        }
        if (api->state(api->object) == MDK_State_Stopped) // waitFor() ignores its timeout
            return true;
        if (chrono::steady_clock::now() >= deadline)
            return false;
    }
}

// Stops the player before it is deleted, without the freeze of https://github.com/wang-bin/fvp/issues/402.
// setState(Stopped) flushes MDK's audio renderer while the audio decoder thread may still be writing to it:
// if that thread takes a completed buffer and then notices the flush, the completion is lost and the flush
// waits for it forever. Unloading the media first ends the decoder threads without a flush, so the flush
// that follows has no writer left to race with.
// The wait ends when the audio thread reports that it is about to exit (the video thread can take a few
// hundred ms to drain its frames), or once the reader has stopped and joined all its decoder threads: when no
// audio thread runs yet (one could start while the media opens), or when the exit event cannot come because
// the callbacks were removed. mdkPlayerAPI_reset() removes them, and a non-owning mdk::Player's destructor
// calls it (fvp's TexturePlayer when its texture is released): dart tears down before releasing the texture.
// A write finishes only once the audio output plays a buffer, and pause or buffering stop the output:
// setState(Playing) resumes it, muted.
// While the media is still opening, state() stays Stopped until the reader's first job and no decoder writes
// yet: the plain stop that dispose always did is kept then.
// When the media is unloaded, Dart gets no callback from the teardown, and callbacks waiting for a dart reply
// (prepare(reply: true)) are released first, as MdkCallbacksUnregisterPort() does: the player is being deleted.
static void tearDown(const mdkPlayerAPI* api, const shared_ptr<Player>& p)
{
    if (api->state(api->object) != MDK_State_Stopped) {
        bool audioRunning = false;
        if (p) {
            p->callbackTypes.store(0, memory_order::release);
            p->stopReplies();
            const scoped_lock lock(p->audioThreadMutex);
            audioRunning = p->audioThreads > 0;
        }
        api->setMute(api->object, true);
        api->setState(api->object, MDK_State_Playing);
        api->setPreloadImmediately(api->object, false); // required by switchBitrateSingleConnection()
        if (!api->switchBitrateSingleConnection(api->object, "", SwitchBitrateCallback{}))
            clog << "fvp teardown: the media could not be unloaded, stopping it directly" << endl;
        else if (!waitForUnload(api, p, audioRunning))
            clog << "fvp teardown: decoder threads still running " << kUnloadTimeout.count() << " ms after the unload, stopping anyway" << endl;
    }
    api->setState(api->object, MDK_State_Stopped);
}

// Tears the player down on a thread of its own, then posts 0 to send_port.
// No stop of MDK returns once the audio output has stopped consuming with buffers queued: when the audio
// device goes away or the audio engine (audiodg.exe) restarts, the XAudio2 voice can stop completing buffers
// for good, and the stop waits for every buffer still queued. The teardown then never ends and the player is
// never deleted, but the dart thread does not wait for it.
FVP_EXPORT void MdkTearDownAsync(int64_t handle, void* post_c_object, int64_t send_port)
{
    const auto api = reinterpret_cast<const mdkPlayerAPI*>(handle);
    const auto it = players.find(handle); // players is used on the dart thread only
    auto p = it == players.cend() ? nullptr : it->second;
    const auto postCObject = reinterpret_cast<bool(*)(Dart_Port, Dart_CObject*)>(post_c_object);
    const auto postGeneration = currentDartPostGeneration();
    thread([=]() mutable {
        tearDown(api, p);
        p.reset(); // before dart deletes the player: a non-owning mdk::Player's destructor calls into it
        Dart_CObject done{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = 0,
            }
        };
        if (!postToDart(postCObject, send_port, &done, postGeneration))
            clog << "MdkTearDownAsync postCObject error" << endl;
    }).detach();
}

FVP_EXPORT bool MdkPrepare(int64_t handle, int64_t pos, int64_t seekFlags, void* post_c_object, int64_t send_port)
{
    const auto it = players.find(handle);
    if (it == players.cend()) {
        return false;
    }
    const auto postCObject = reinterpret_cast<bool(*)(Dart_Port, Dart_CObject*)>(post_c_object);
    const auto postGeneration = currentDartPostGeneration();
    auto sp = it->second;
    auto wp = weak_ptr<Player>(sp);
    const auto callbackState = sp->callbackState;
    const auto tid = this_thread::get_id();
    sp->set(mdk::State::Stopped);
    sp->waitFor(mdk::State::Stopped); // ensure correct state
    sp->prepare(pos, [send_port, postCObject, postGeneration, wp, callbackState, tid](int64_t position, bool* boost){
        Player::CallbackGuard callback(wp, callbackState);
        if (!callback)
            return false;
        auto p = callback.get();
        const auto info = p->mediaInfo();
        const auto type = int(CallbackType::Prepared);
        unique_lock lock(p->mtx[type]);
        p->dataReady[type] = false;
        Dart_CObject t{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = type,
            }
        };
        Dart_CObject v{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = position,
            }
        };
// live video duration is 0 when prepared, and then increases to max read time
        Dart_CObject live{
            .type = Dart_CObject_kBool,
            .value = {
                .as_bool = info.duration <= 0,
            }
        };
        Dart_CObject* arr[] = { &t, &v, &live };
        Dart_CObject msg {
            .type = Dart_CObject_kArray,
            .value = {
                .as_array = {
                    .length = std::size(arr),
                    .values = arr,
                },
            },
        };
        if (!postToDart(postCObject, send_port, &msg, postGeneration)) {
            clog << __func__ << __LINE__ << " postCObject error" << endl; // when?
            return false;
        }
        if (!p->reply[type].load(memory_order::acquire))
            return true;
        if (tid == this_thread::get_id()) {// FIXME: can not convert dart non-static function to native function, and dart object has no address, so func(context, args) is impossible too
            clog << __func__ << "callback in main thread. won't wait callback" << endl;
            return true;
        }
        p->cv[type].wait(lock, [=]{
            return p->dataReady[type] || !(p->callbackTypes.load(memory_order::acquire) & (1 << type));
        });
        *boost = p->data[type].prepared.boost;
        return p->data[type].prepared.ret;
    }, mdk::SeekFlag(seekFlags));
    return true;
}

FVP_EXPORT bool MdkSeek(int64_t handle, int64_t pos, int64_t seekFlags, void* post_c_object, int64_t send_port)
{
    const auto it = players.find(handle);
    if (it == players.cend()) {
        return false;
    }
    const auto postCObject = reinterpret_cast<bool(*)(Dart_Port, Dart_CObject*)>(post_c_object);
    const auto postGeneration = currentDartPostGeneration();
    auto sp = it->second;
    return sp->seek(pos, mdk::SeekFlag(seekFlags), [=](int64_t position){
        Dart_CObject t{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = CallbackType::Seek,
            }
        };
        Dart_CObject v{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = position,
            }
        };
        Dart_CObject* arr[] = { &t, &v };
        Dart_CObject msg {
            .type = Dart_CObject_kArray,
            .value = {
                .as_array = {
                    .length = std::size(arr),
                    .values = arr,
                },
            },
        };
        if (!postToDart(postCObject, send_port, &msg, postGeneration)) {
            clog << __func__ << __LINE__ << " postCObject error" << endl; // when?
            return false;
        }
        return true;
    });
}

extern "C" void* MdkGetPlayerVid(int64_t texId);

FVP_EXPORT bool MdkSnapshot(int64_t handle, int64_t texId, int w, int h, void* post_c_object, int64_t send_port)
{
    const auto it = players.find(handle);
    if (it == players.cend()) {
        return false;
    }
    const auto postCObject = reinterpret_cast<bool(*)(Dart_Port, Dart_CObject*)>(post_c_object);
    const auto postGeneration = currentDartPostGeneration();
    auto sp = it->second;
    Player::SnapshotRequest req{
        .width = w,
        .height = h,
    };
    sp->snapshot(&req, [=](const Player::SnapshotRequest* ret, double frameTime)->string {
        Dart_CObject t{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = CallbackType::Snapshot,
            }
        };
        Dart_CObject v{
            .type = Dart_CObject_kTypedData, // copy to dart. External: no copy
            .value = {
                .as_typed_data = {
                    .type = Dart_TypedData_kUint8,
                    .length = ret->stride * ret->height,
                    .values = ret->data,
                },
            }
        };
        Dart_CObject* arr[] = { &t, &v };
        Dart_CObject msg {
            .type = Dart_CObject_kArray,
            .value = {
                .as_array = {
                    .length = std::size(arr),
                    .values = arr,
                },
            },
        };
        if (!postToDart(postCObject, send_port, &msg, postGeneration)) {
            clog << __func__ << __LINE__ << " postCObject error" << endl; // when?
            return {};
        }
        return {};
    }
#ifdef __ANDROID__
        , MdkGetPlayerVid(texId)
#endif
    );
    return true;
}
