// Stands in for libmdk and libfvp, and records the order of the calls that
// matter for the initial tracks. prepare() fails, which ends the creation.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static char calls[1024];

static void record(const char* call) {
    strncat(calls, call, sizeof(calls) - strlen(calls) - 1);
}

const char* recordedCalls(void) { return calls; }
void clearCalls(void) { calls[0] = 0; }

// Functions of mdkPlayerAPI. The test fills the struct, because its header is not
// part of this repository.
void recordSetMedia(void* object, const char* url) { record("setMedia "); }
void recordSetActiveTracks(void* object, int type, const int* tracks, size_t count) {
    char call[64];
    snprintf(call, sizeof(call), "setActiveTracks(%d,%zu) ", type, count);
    record(call);
}

void ignoreCall(void) {}

static void* player_api;
void setPlayerApi(void* api) { player_api = api; }
void* mdkPlayerAPI_new(void) { return player_api; }

bool MdkPrepare(int64_t handle, int64_t pos, int64_t flags, void* post, int64_t port) {
    record("prepare ");
    return false;
}

void MDK_setGlobalOptionString(const char* key, const char* value) {}
void MDK_setGlobalOptionInt32(const char* key, int value) {}
void MdkSetKey(const char* key) {}
void MdkCallbacksRegisterPort(int64_t handle, void* post, int64_t port) {}
void MdkCallbacksUnregisterPort(int64_t handle) {}
void MdkCallbacksRegisterType(int64_t handle, int type, bool reply) {}
void MdkCallbacksUnregisterType(int64_t handle, int type) {}
