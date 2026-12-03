#pragma once

#include "tasks.h"

struct LyraNativeAsync;
struct uv_loop_s;
using LyraNativeSubmit = bool (*)(LyraNativeAsync*, void*);
using LyraNativeCancel = void (*)(void*);
enum class LyraNativeWait { Io, Semaphore };

LyraTask* lyraTaskNative(LyraNativeSubmit submit, LyraNativeCancel cancel, void* data, void* rejected = nullptr,
    LyraNativeWait wait = LyraNativeWait::Io);
uv_loop_s* lyraNativeLoop(LyraNativeAsync* operation);
bool lyraNativeTryComplete(LyraNativeAsync* operation, void* boxed, LyraTask* cleanup = nullptr, LyraTask* owner = nullptr);
bool lyraNativeTryCompleteTransfer(LyraNativeAsync* operation, void* boxed, void (*prepare)(void*), void* data);
bool lyraNativeCancelled(LyraNativeAsync* operation);
void lyraNativeComplete(LyraNativeAsync* operation, void* boxed = nullptr);
void lyraNativeKeepCleanup(LyraTask* cleanup);
