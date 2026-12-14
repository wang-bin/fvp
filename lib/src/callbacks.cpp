// Copyright 2022-2026 Wang Bin. All rights reserved.
// AI participated
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "mdk/Player.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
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

// The global log callback that posts to dart (Logger('mdk')), also used for fvp's own warnings.
static mutex logHandlerMutex;
static function<void(mdk::LogLevel, const char*)> logHandler;

#ifdef _WIN32
extern "C" __declspec(dllimport) void __stdcall OutputDebugStringA(const char*);
#endif

// stderr is lost in a Windows GUI app: warnings go to dart's log when its port is registered, and to the debugger.
static void logWarning(const string& msg)
{
    const auto line = "fvp: " + msg + "\n";
    function<void(mdk::LogLevel, const char*)> handler;
    {
        const scoped_lock lock(logHandlerMutex);
        handler = logHandler;
    }
    if (handler)
        handler(mdk::LogLevel::Warning, line.c_str());
    else
        clog << line << flush;
#ifdef _WIN32
    OutputDebugStringA(line.c_str());
#endif
}

static void setLogHandler(function<void(mdk::LogLevel, const char*)> handler)
{
    {
        const scoped_lock lock(logHandlerMutex);
        logHandler = handler;
    }
    mdk::setLogHandler(handler);
}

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
        setLogHandler([=](mdk::LogLevel level, const char* logMsg){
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
        setLogHandler(nullptr);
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
        setLogHandler(nullptr);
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

// Waits for the decoder threads to end after the media was unloaded: until the audio thread that was seen
// running reports that it is about to exit, or until the reader has stopped and joined its threads. A count
// still at 0 proves nothing (an audio thread can start while the media opens), so without an audio thread seen
// the wait is for Stopped.
// The wait is bounded at 5 s, then the player is stopped anyway (logged). A healthy unload ends in tens of ms.
// Past 5 s the audio output is degraded or dead: measured on 2026-12-14 with audiodg hanging and restarting,
// ~3,800 such stops returned within the bound and none froze, while waiting on left players for ~40 s; and a
// dead output frees a player neither way, even after the output comes back.
static void waitForUnload(const mdkPlayerAPI* api, const shared_ptr<Player>& p, int64_t handle, bool sawAudio)
{
    using namespace chrono;
    const auto deadline = steady_clock::now() + seconds(5);
    for (;;) {
        const auto step = milliseconds(5);
        if (p) {
            unique_lock lock(p->audioThreadMutex); // the event callback takes it: never held while calling into MDK
            // wakes at once when an audio thread starts, or exits once one was seen
            p->audioThreadCv.wait_for(lock, step, [&] { return sawAudio ? p->audioThreads <= 0 : p->audioThreads > 0; });
            if (sawAudio && p->audioThreads <= 0)
                return;
            sawAudio = p->audioThreads > 0;
        } else {
            this_thread::sleep_for(step);
        }
        if (api->state(api->object) == MDK_State_Stopped) // waitFor() ignores its timeout
            return;
        if (steady_clock::now() >= deadline) {
            logWarning("player " + to_string(handle) + " teardown: decoder threads still running 5 s after the unload"
                       " (audio output degraded or lost?), stopping anyway");
            return;
        }
    }
}

// Stops the player before it is deleted, without the freeze of https://github.com/wang-bin/fvp/issues/402.
// setState(Stopped) flushes MDK's audio renderer while the audio decoder thread may still be writing to it:
// if that thread takes a completed buffer and then notices the flush, the completion is lost and the flush
// waits for it forever. Unloading the media first ends the decoder threads without a flush, so the flush
// that follows has no writer left to race with.
// The end of the audio thread is known from its "thread.audio" events, which need the player's callbacks:
// mdkPlayerAPI_reset() removes them, and a non-owning mdk::Player's destructor calls it (fvp's TexturePlayer
// when its texture is released), so dart releases the texture only after the teardown.
// A write finishes only once the audio output plays a buffer, and pause or buffering stop the output:
// setState(Playing) resumes it, muted. A next media or a loop would start decoders again: both are cleared.
// While the media is still opening, state() stays Stopped until the reader's first job and no decoder writes
// yet: the plain stop that dispose always did is kept then.
// The final waitFor(Stopped) lets the stop finish here rather than in mdkPlayerAPI_delete() on the dart thread
// (measured: delete p99 117 -> 67 ms, max 444 -> 96 ms).
static void tearDown(const mdkPlayerAPI* api, const shared_ptr<Player>& p, int64_t handle)
{
    api->setNextMedia(api->object, nullptr, -1, MDK_SeekFlag_Default);
    api->setLoop(api->object, 0);
    bool audioCounted = false;
    if (p) {
        const scoped_lock lock(p->audioThreadMutex);
        audioCounted = p->audioThreads > 0;
    }
    if (api->state(api->object) != MDK_State_Stopped || audioCounted) {
        api->setMute(api->object, true);
        api->setState(api->object, MDK_State_Playing);
        api->setPreloadImmediately(api->object, false); // required by switchBitrateSingleConnection()
        if (api->switchBitrateSingleConnection(api->object, "", SwitchBitrateCallback{}))
            waitForUnload(api, p, handle, audioCounted);
        else
            logWarning("player " + to_string(handle) + " teardown: the media could not be unloaded, stopping it directly");
    }
    api->setState(api->object, MDK_State_Stopped);
    api->waitFor(api->object, MDK_State_Stopped, -1);
}

// Tears the player down on a thread of its own, then posts 0 to send_port.
// No stop of MDK returns once the audio output has stopped consuming with buffers queued: when the audio
// device goes away or the audio engine (audiodg.exe) restarts, the XAudio2 voice can stop completing buffers
// for good, and the stop waits for every buffer still queued. The teardown then never ends and the player is
// never deleted, but the dart thread does not wait for it.
// On the dart thread, before the teardown starts: the player leaves `players` (used on the dart thread only), so
// a dispose retried after a failure finds no callbacks and only stops; dart gets no more callbacks, and those
// waiting for a dart reply (prepare(reply: true)) are released. Its "thread.audio" events keep being counted
// until the teardown closes the callbacks, after the stop.
FVP_EXPORT void MdkTearDownAsync(int64_t handle, void* post_c_object, int64_t send_port)
{
    const auto api = reinterpret_cast<const mdkPlayerAPI*>(handle);
    shared_ptr<Player> p;
    if (const auto it = players.find(handle); it != players.cend()) {
        p = it->second;
        players.erase(it);
        p->callbackTypes.store(0, memory_order::release);
        p->stopReplies();
    }
    const auto postCObject = reinterpret_cast<bool(*)(Dart_Port, Dart_CObject*)>(post_c_object);
    const auto postGeneration = currentDartPostGeneration();
    thread([=]() mutable {
        tearDown(api, p, handle);
        if (p) {
            p->stopCallbacks(); // waits for the callbacks in flight: none may outlive the player dart deletes
            p.reset(); // before dart deletes the player: a non-owning mdk::Player's destructor calls into it
        }
        Dart_CObject done{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = 0,
            }
        };
        if (!postToDart(postCObject, send_port, &done, postGeneration))
            logWarning("player " + to_string(handle) + " teardown: could not post its end to dart");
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
