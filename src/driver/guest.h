/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include "probe.h"

#define PG_GUEST_IOCTL 0x00226008U
#define PG_GUEST_BASE 0x40000000ULL
#define PG_GUEST_CHUNK 0x200000U
#define PG_GUEST_LIMIT (128U * 1024U * 1024U)
#define PG_ANDROID_RAM_MIN (64U * 1024U * 1024U)
#define PG_ANDROID_RAM_4G (4096ULL * 1024U * 1024U)
#define PG_ANDROID_RAM_MAX (16384ULL * 1024U * 1024U)
#define PG_ANDROID_CPUS_MAX 8U
#define PG_GUEST_INPUT_LIMIT (48U * 1024U * 1024U)
#define PG_ANDROID_INPUT_LIMIT (64U * 1024U * 1024U)
#define PG_GUEST_TRACE 56U
#define PG_GUEST_CONSOLE 32768U
#define PG_GUEST_COMMAND 512U
#define PG_GUEST_MAGIC 0x31564750U
#define PG_GUEST_LEND 1U
#define PG_GUEST_DISPLAY 2U
#define PG_GUEST_BLOCK 4U
#define PG_GUEST_BLOCK_RO 8U
#define PG_GUEST_BLOCK_PCI 16U
#define PG_GUEST_GPU 32U
#define PG_GUEST_VSOCK 64U
#define PG_GUEST_CUTTLEFISH_CONSOLE 128U
#define PG_GUEST_INTERACTIVE 256U
#define PG_GUEST_RAM_4G 512U
#define PG_GUEST_SMP 1024U
#define PG_GUEST_LARGE_DMA 2048U
#define PG_GUEST_GPU_ARENA 4096U
#define PG_GUEST_GPU_LARGE_ARENA 8192U
// PGV1 extensions. Preserve existing one/two-CPU and 4 GiB packets.
#define PG_GUEST_RAM_MIB 16384U
#define PG_GUEST_DISPLAY_DMA 32768U
#define PG_GUEST_CPU_SHIFT 16U
#define PG_GUEST_CPU_MASK (15U << PG_GUEST_CPU_SHIFT)
#define PG_DISPLAY_STATUS 0x0022600cU
#define PG_DISPLAY_FRAME 0x00226010U
#define PG_DISPLAY_INPUT 0x0022a014U
#define PG_DISPLAY_SERIAL 0x00226018U
#define PG_GPU_WINDOW_IOCTL 0x00226040U
#define PG_GPU_RELEASE_IOCTL 0x00226044U
#define PG_GPU_ENABLE_IOCTL 0x00226048U
#define PG_GPU_READ_IOCTL 0x0022604cU
#define PG_GPU_REPLY_IOCTL 0x00226050U
#define PG_GPU_PIXELS_IOCTL 0x00226054U
#define PG_GPU_COMMAND_MAX 65536U
#define PG_GPU_REPLY_MAX 384U
#define PG_DISPLAY_WIDTH 800U
#define PG_DISPLAY_HEIGHT 480U
#define PG_DISPLAY_BYTES (PG_DISPLAY_WIDTH * PG_DISPLAY_HEIGHT * 4)
#define PG_DISPLAY_IPA 0x0a000000ULL
#define PG_DISPLAY_CONTROL_IPA 0x0a200000ULL

enum PianoDisplayInput { DisplayPointer = 1, DisplayClick, DisplayKey, DisplayStop, DisplayPower };

typedef struct {
    uint32_t Version, Active, Width, Height, Frame, InputReady;
} PG_DISPLAY_STATE;

typedef struct {
    uint32_t Kind, X, Y, Value;
} PG_DISPLAY_EVENT;

typedef struct {
    uint64_t Address, GuestAddress;
    uint32_t Size, Reserved;
} PG_GPU_WINDOW;

enum GuestKind { GuestFixture = 1, GuestLinux = 2, GuestAndroid = 3 };
enum GuestStage {
    GuestVerify = 1, GuestAllocateMemory, GuestOpenRm, GuestAllocateId, GuestSecureAssign,
    GuestShareParcel, GuestConfigure, GuestInit, GuestReady, GuestResources, GuestContext,
    GuestStart, GuestRun, GuestStop, GuestReset, GuestReclaim, GuestRestore,
    GuestFreeId, GuestDone
};

typedef struct {
    uint32_t Magic, Version, Size, Kind;
    uint32_t MemoryBytes, EntryOffset, DtbOffset, DtbLength;
    uint32_t Segments, CommandBytes, Flags, LimitToLowMemory, ImageBytes, Base, Reserved[2];
} PG_GUEST_REQUEST;

typedef struct {
    uint32_t FileOffset, GuestOffset, Bytes, Reserved;
} PG_GUEST_SEGMENT;

typedef struct {
    uint32_t Stage, Operation, NtStatus, RmError;
    uint64_t Detail;
} PG_GUEST_EVENT;

typedef struct {
    uint32_t Version, Size, Stage, NtStatus;
    uint32_t CleanupStatus, Quarantined, HostVmid, GuestVmid;
    uint32_t MemoryBytes, Extents, Parcel, VmStatus;
    uint32_t RunCalls, ConsoleBytes, CommandBytesSent, Events;
    uint64_t LastRunStatus, LastRunState, FaultAddress;
    uint32_t SecondaryRunCalls, CpuCount;
    PG_GUEST_EVENT Trace[PG_GUEST_TRACE];
    uint8_t Console[PG_GUEST_CONSOLE];
} PG_GUEST_RESULT;

_Static_assert(sizeof(PG_GUEST_REQUEST) == 64, "Guest request ABI");
_Static_assert(sizeof(PG_GUEST_EVENT) == 24, "Guest event ABI");
_Static_assert(sizeof(PG_GUEST_RESULT) == 34208, "Guest result ABI");

NTSTATUS PianoCallHvc(uint64_t Function, uint64_t A, uint64_t B, uint64_t C,
                      uint64_t D, uint64_t Output[4]);
NTSTATUS PianoVerifyTransport(PIANO_RM_RESULT *Transport);
NTSTATUS PianoRunGuest(const UCHAR *Input, ULONG InputBytes, PG_GUEST_RESULT *Result, PIRP Irp);
VOID PianoDisplayInitialize(VOID);
NTSTATUS PianoDisplayControl(ULONG Control, PVOID Buffer, ULONG Input, ULONG Output, PULONG Returned);
VOID PianoGpuInitialize(VOID);
NTSTATUS PianoGpuWindow(PG_GPU_WINDOW *Window);
NTSTATUS PianoGpuRelease(VOID);
NTSTATUS PianoGpuRendererControl(ULONG Control, PVOID Buffer, ULONG Input, ULONG Output, PULONG Returned);
