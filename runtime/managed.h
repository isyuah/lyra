#ifndef LYRA_RUNTIME_MANAGED_H
#define LYRA_RUNTIME_MANAGED_H

#include <stddef.h>
#include "exceptions.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LyraGcRoot LyraGcRoot;
typedef struct LyraCleanup LyraCleanup;
typedef const LyraException *(*LyraCleanupCall)(void *environment);
typedef void (*LyraGcFinalizer)(void *object, void *data);

void *lyraGcAlloc(size_t bytes);
void *lyraGcAllocAtomic(size_t bytes);
void lyraGcCollect(void);
void lyraGcKeepAlive(const void *object);
void lyraGcFinalizeUnordered(void *object, LyraGcFinalizer finalize);
LyraGcRoot *lyraGcRootCreate(void *value);
void *lyraGcRootGet(const LyraGcRoot *root);
void lyraGcRootDrop(LyraGcRoot *root);
void lyraCleanupPush(LyraCleanup **stack, LyraCleanupCall call, void *environment);
const LyraException *lyraCleanupUntil(LyraCleanup **stack, const LyraCleanup *mark, const LyraException *primary);
int lyraGcEnterWorker(void);
void lyraGcLeaveWorker(int registration);
void lyraCancellationShieldEnter(void);
void lyraCancellationShieldLeave(void);
int lyraCancellationShielded(void);

#ifdef __cplusplus
}
#endif

#endif
