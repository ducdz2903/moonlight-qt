#pragma once

#include <QString>

class NvComputer;

// SDL user event code used to hand received clipboard data to the main thread
#define SDL_CODE_CLIPBOARD_APPLY 200

// Two-way clipboard and file transfer with a host running a Sunshine build
// that exposes the /clipboard/* endpoints.
//
// All public functions must be called on the SDL main thread. Network
// transfers run on a worker thread so the stream keeps rendering.
class ClipboardSync
{
public:
    // Send the local clipboard (text, image or files) to the host clipboard.
    // Falls back to typing the text if the host doesn't support clipboard sync.
    static void sendToHost(NvComputer* computer);

    // Copy the host clipboard (text, image or files) to the local clipboard.
    static void fetchFromHost(NvComputer* computer);

    // Handle an SDL_CODE_CLIPBOARD_APPLY event on the main thread.
    static void applyOnMainThread(void* payload);

    // Show a message in the stream's status overlay. Safe to call from any
    // thread; with autoHide the message disappears after a few seconds.
    static void showStreamStatus(const QString& text, bool autoHide);
};
