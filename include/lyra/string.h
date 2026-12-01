#ifndef LYRA_STRING_H
#define LYRA_STRING_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LyraString LyraString;

typedef struct LyraStringView {
    const char *data;
    size_t size;
} LyraStringView;

LyraStringView lyraStringView(const LyraString *value);

typedef struct LyraBytes LyraBytes;

typedef struct LyraBytesView {
    const unsigned char *data;
    size_t size;
} LyraBytesView;

LyraBytesView lyraBytesView(const LyraBytes *value);
/* Copies a native byte range into a managed immutable value. The source must
 * remain readable until the call returns. An empty range may use NULL. */
const LyraBytes *lyraBytesCopy(const void *data, size_t size);

typedef struct LyraByteSlice LyraByteSlice;
typedef void (*LyraReadByteRange)(const unsigned char *data, size_t size, void *context);
typedef void (*LyraWriteByteRange)(unsigned char *data, size_t size, void *context);

/* Acquire a range from ByteView.nativeHandle() or MutableByteView.nativeHandle().
 * Returns 1 after invoking the callback or 0 if the lease conflicts or has
 * ended. The pointer is valid only for the synchronous callback. The callback
 * must not retain it, unwind through C, or use it from another thread. */
unsigned char lyraByteWithRead(const LyraByteSlice *view, LyraReadByteRange use, void *context);
unsigned char lyraByteWithWrite(const LyraByteSlice *view, LyraWriteByteRange use, void *context);

#ifdef __cplusplus
}
#endif

#endif
