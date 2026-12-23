/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "guest-private.h"

#define PG_DISPLAY_TAG 'dGgP'
#define PG_DISPLAY_QUEUE 32U

typedef struct {
    uint8_t Draw[PG_DISPLAY_BYTES], Shown[PG_DISPLAY_BYTES];
    ULONG Frame, NextEvent, EventCount;
    PG_DISPLAY_EVENT Events[PG_DISPLAY_QUEUE];
    volatile LONG Stop, FrameRequested;
    volatile LONG64 LastContact;
    uint64_t LastFrame;
    BOOLEAN AutoPresent, Dirty;
    ULONG ConsoleBytes;
    uint8_t Console[PG_GUEST_CONSOLE];
} PG_DISPLAY;

static FAST_MUTEX DisplayLock;
static PG_DISPLAY *Display;

VOID PianoDisplayInitialize(VOID)
{
    ExInitializeFastMutex(&DisplayLock);
    PgVsockInitialize();
}

NTSTATUS PgDisplayAttach(VOID)
{
    PG_DISPLAY *display = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*display), PG_DISPLAY_TAG);
    if (!display)
        return STATUS_INSUFFICIENT_RESOURCES;
    display->LastContact = (LONG64)KeQueryInterruptTime();
    ExAcquireFastMutex(&DisplayLock);
    Display = display;
    ExReleaseFastMutex(&DisplayLock);
    return STATUS_SUCCESS;
}

VOID PgDisplayDetach(VOID)
{
    ExAcquireFastMutex(&DisplayLock);
    PG_DISPLAY *display = Display;
    Display = NULL;
    ExReleaseFastMutex(&DisplayLock);
    ExFreePoolWithTag(display, PG_DISPLAY_TAG);
}

NTSTATUS PgDisplayTick(PBOOLEAN Stop)
{
    const uint64_t contact = (uint64_t)InterlockedCompareExchange64(&Display->LastContact, 0, 0);
    const uint64_t now = KeQueryInterruptTime();
    if (Display->AutoPresent && Display->Dirty && now - Display->LastFrame >= 500000ULL) {
        ExAcquireFastMutex(&DisplayLock);
        RtlCopyMemory(Display->Shown, Display->Draw, PG_DISPLAY_BYTES);
        if (!++Display->Frame)
            ++Display->Frame;
        ExReleaseFastMutex(&DisplayLock);
        Display->LastFrame = now;
        Display->Dirty = FALSE;
    }
    *Stop = PgDisplayStopRequested();
    return !*Stop && now - contact > 200000000ULL ? STATUS_IO_TIMEOUT : STATUS_SUCCESS;
}

BOOLEAN PgDisplayStopRequested(VOID)
{
    return InterlockedCompareExchange(&Display->Stop, 0, 0) != 0;
}

BOOLEAN PgDisplayHasFrame(VOID)
{
    return Display->Frame != 0;
}

BOOLEAN PgDisplayFrameRequested(VOID)
{
    // A background keep-alive polls STATUS only. A real pixel reader opts
    // the legacy scanout back in until display detach, even for a static app.
    return InterlockedCompareExchange(&Display->FrameRequested, 0, 0) != 0;
}

VOID PgDisplayPublish(const uint8_t *Pixels, ULONG Pitch, BOOLEAN SwapRedBlue)
{
    ExAcquireFastMutex(&DisplayLock);
    PG_DISPLAY *display = Display;
    if (display) {
        for (ULONG y = 0; y < PG_DISPLAY_HEIGHT; ++y) {
            const uint8_t *row = Pixels + y * Pitch;
            uint8_t *out = display->Shown + y * PG_DISPLAY_WIDTH * 4;
            if (!SwapRedBlue) {
                RtlCopyMemory(out, row, PG_DISPLAY_WIDTH * 4);
            } else {
                for (ULONG x = 0; x < PG_DISPLAY_WIDTH * 4; x += 4) {
                    out[x] = row[x + 2];
                    out[x + 1] = row[x + 1];
                    out[x + 2] = row[x];
                    out[x + 3] = row[x + 3];
                }
            }
        }
        if (!++display->Frame)
            ++display->Frame;
    }
    ExReleaseFastMutex(&DisplayLock);
}

VOID PgDisplaySerial(uint8_t Letter)
{
    ExAcquireFastMutex(&DisplayLock);
    PG_DISPLAY *display = Display;
    if (display) {
        if (display->ConsoleBytes == sizeof(display->Console)) {
            const ULONG drop = 4096;
            RtlMoveMemory(display->Console, display->Console + drop, sizeof(display->Console) - drop);
            display->ConsoleBytes -= drop;
        }
        display->Console[display->ConsoleBytes++] = Letter;
    }
    ExReleaseFastMutex(&DisplayLock);
}

static NTSTATUS QueueInput(PG_DISPLAY *Display, const PG_DISPLAY_EVENT *Event)
{
    if (Event->Kind == DisplayStop) {
        InterlockedExchange(&Display->Stop, 1);
        return STATUS_SUCCESS;
    }
    if (Event->Kind < DisplayPointer || Event->Kind > DisplayPower ||
        Event->X >= PG_DISPLAY_WIDTH || Event->Y >= PG_DISPLAY_HEIGHT || Event->Value > UINT8_MAX)
        return STATUS_INVALID_PARAMETER;
    if (Display->EventCount == PG_DISPLAY_QUEUE)
        return STATUS_DEVICE_BUSY;
    const ULONG index = (Display->NextEvent + Display->EventCount) % PG_DISPLAY_QUEUE;
    Display->Events[index] = *Event;
    ++Display->EventCount;
    return STATUS_SUCCESS;
}

NTSTATUS PianoDisplayControl(ULONG Control, PVOID Buffer, ULONG Input, ULONG Output, PULONG Returned)
{
    NTSTATUS status = STATUS_SUCCESS;
    ExAcquireFastMutex(&DisplayLock);
    PG_DISPLAY *display = Display;
    if (Control == PG_DISPLAY_STATUS && !Input && Output >= sizeof(PG_DISPLAY_STATE)) {
        if (display)
            InterlockedExchange64(&display->LastContact, (LONG64)KeQueryInterruptTime());
        PG_DISPLAY_STATE *state = Buffer;
        const ULONG frame = display ? display->Frame : 0;
        *state = (PG_DISPLAY_STATE){1, display != NULL, PG_DISPLAY_WIDTH, PG_DISPLAY_HEIGHT, frame,
                                    display && frame && !display->Stop};
        *Returned = sizeof(*state);
    } else if (Control == PG_DISPLAY_FRAME && !Input && Output == PG_DISPLAY_BYTES) {
        if (display)
            InterlockedExchange(&display->FrameRequested, 1);
        if (display && display->Frame) {
            RtlCopyMemory(Buffer, display->Shown, PG_DISPLAY_BYTES);
            *Returned = PG_DISPLAY_BYTES;
        } else {
            status = STATUS_DEVICE_NOT_READY;
        }
    } else if (Control == PG_DISPLAY_SERIAL && !Input && Output == PG_GUEST_CONSOLE) {
        if (display) {
            RtlCopyMemory(Buffer, display->Console, display->ConsoleBytes);
            *Returned = display->ConsoleBytes;
        } else {
            status = STATUS_DEVICE_NOT_READY;
        }
    } else if (Control == PG_DISPLAY_INPUT && Input == sizeof(PG_DISPLAY_EVENT) && !Output) {
        status = display ? QueueInput(display, Buffer) : STATUS_DEVICE_NOT_READY;
    } else {
        status = STATUS_INVALID_BUFFER_SIZE;
    }
    ExReleaseFastMutex(&DisplayLock);
    return status;
}

BOOLEAN PgDisplayMmio(BOOLEAN Write, uint64_t Address, ULONG Bytes, uint64_t *Value)
{
    if (Bytes != 1 && Bytes != 2 && Bytes != 4 && Bytes != 8)
        return FALSE;
    PG_DISPLAY *display = Display;
    if (Address >= PG_DISPLAY_IPA && Address - PG_DISPLAY_IPA <= PG_DISPLAY_BYTES - Bytes) {
        uint8_t *pixels = display->Draw + (SIZE_T)(Address - PG_DISPLAY_IPA);
        if (Write) {
            RtlCopyMemory(pixels, Value, Bytes);
            display->Dirty = TRUE;
        } else {
            *Value = 0;
            RtlCopyMemory(Value, pixels, Bytes);
        }
        return TRUE;
    }
    if (Address != PG_DISPLAY_CONTROL_IPA || Bytes != 8)
        return FALSE;

    ExAcquireFastMutex(&DisplayLock);
    if (Write) {
        if (*Value == 2) {
            display->AutoPresent = TRUE;
        } else if (*Value == 1) {
            RtlCopyMemory(display->Shown, display->Draw, PG_DISPLAY_BYTES);
            if (!++display->Frame)
                ++display->Frame;
            display->Dirty = FALSE;
        }
    } else {
        *Value = 0;
        if (display->EventCount) {
            const PG_DISPLAY_EVENT *event = &display->Events[display->NextEvent];
            *Value = event->Kind | ((uint64_t)event->X << 8) |
                     ((uint64_t)event->Y << 20) | ((uint64_t)event->Value << 32);
            display->NextEvent = (display->NextEvent + 1) % PG_DISPLAY_QUEUE;
            --display->EventCount;
        }
    }
    ExReleaseFastMutex(&DisplayLock);
    return TRUE;
}
