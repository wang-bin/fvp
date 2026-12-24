// Stands in for libmdk and libfvp. Closing a player waits until the test allows
// it, like a media thread that does not answer.
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>
#include "../../lib/src/dart_api_types.h"

static atomic_bool close_allowed;
static atomic_int close_calls;

void allowClose(bool value) { atomic_store(&close_allowed, value); }
int closeCalls(void) { return atomic_load(&close_calls); }

void* mdkPlayerAPI_new(void) { return malloc(1); }

typedef struct {
    int64_t handle;
    bool (*post)(Dart_Port, Dart_CObject*);
    int64_t port;
} Close;

static void* closePlayer(void* arg) {
    Close* task = arg;
    while (!atomic_load(&close_allowed))
        usleep(1000);
    free((void*)task->handle);
    Dart_CObject done = {.type = Dart_CObject_kBool, .value = {.as_bool = true}};
    task->post(task->port, &done);
    free(task);
    return NULL;
}

void MdkPlayerClose(int64_t handle, void* post, int64_t port) {
    atomic_fetch_add(&close_calls, 1);
    Close* task = malloc(sizeof(Close));
    *task = (Close){handle, (bool (*)(Dart_Port, Dart_CObject*))post, port};
    pthread_t thread;
    pthread_create(&thread, NULL, closePlayer, task);
    pthread_detach(thread);
}

void MdkCallbacksRegisterPort(int64_t handle, void* post, int64_t port) {}
void MdkCallbacksRegisterType(int64_t handle, int type, bool reply) {}
