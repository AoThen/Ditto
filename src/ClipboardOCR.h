#pragma once
#include "Clip.h"
#include <atomic>

// Context for fire-and-forget OCR worker threads. RunOCR serializes on a
// lock, so extra workers only hold their full-size image buffer while
// queued; OcrQueueEnqueue therefore caps concurrency and parks the rest.
struct OcrWorkContext
{
    virtual ~OcrWorkContext() {}
    virtual void Run() = 0;

    // AfxBeginThread wrapper: runs the work, releases the concurrency slot,
    // dispatches one queued context, then destroys this.
    static UINT ThreadProc(LPVOID pParam);
};

void OcrQueueEnqueue(OcrWorkContext* pContext);
void OcrQueueDrainForExit();

bool ExtractClipImageData(CClip* pClip);
CStringW RunOCR(const std::vector<BYTE>& data, int w, int h, int stride);
void CleanupOCR();

extern std::atomic<int> g_ocrThreadCount;