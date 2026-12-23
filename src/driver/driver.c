/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ntifs.h>
#include <wdmsec.h>
#include <aux_klib.h>
#include "../handoff.h"
#include "probe.h"
#include "guest-private.h"

#define PG_POOL_TAG 'mRgP'
#define PG_DEADLINE_100NS 8000000ULL
#define PG_RETRY_100NS (-10000LL)
#define PG_QUEUE_EMPTY 60U
#define PG_QUEUE_FULL 61U

typedef struct {
    UCHAR Data[36 + sizeof(PG_HANDOFF)];
} PG_FIRMWARE_BYTES;

#if defined(PG_GPU_INSTANCE)
#define PG_DEVICE_BASENAME L"PianoGunyahRmProbeGpu"
#elif defined(PG_LIVE_INSTANCE)
#define PG_DEVICE_BASENAME L"PianoGunyahRmProbeLive"
#else
#define PG_DEVICE_BASENAME L"PianoGunyahRmProbe"
#endif
static const UNICODE_STRING DeviceName = RTL_CONSTANT_STRING(L"\\Device\\" PG_DEVICE_BASENAME);
static const UNICODE_STRING LinkName = RTL_CONSTANT_STRING(L"\\DosDevices\\" PG_DEVICE_BASENAME);
static const UNICODE_STRING AdminSystem = RTL_CONSTANT_STRING(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");
static const GUID ProbeClass = {0xcb77e1f1, 0xfd62, 0x4a45, {0xb4, 0x6a, 0x07, 0x07, 0xaf, 0xc9, 0xbe, 0xcc}};
static volatile LONG Started;

extern ULONG PianoCurrentEl(VOID);
extern VOID PianoHvc(const uint64_t Args[5], uint64_t Result[4]);
extern VOID PianoHvcRun(const uint64_t Args[5], uint64_t Result[5]);

static uint16_t Get16(const UCHAR *Data)
{
    return (uint16_t)(Data[0] | ((uint16_t)Data[1] << 8));
}

static uint32_t Get32(const UCHAR *Data)
{
    return (uint32_t)Get16(Data) | ((uint32_t)Get16(Data + 2) << 16);
}

static VOID Put16(UCHAR *Data, uint16_t Value)
{
    Data[0] = (UCHAR)Value;
    Data[1] = (UCHAR)(Value >> 8);
}

static VOID Put32(UCHAR *Data, uint32_t Value)
{
    Put16(Data, (uint16_t)Value);
    Put16(Data + 2, (uint16_t)(Value >> 16));
}

static NTSTATUS ReadHandoff(PG_HANDOFF *Handoff)
{
    PG_FIRMWARE_BYTES firmware;
    ULONG size = 0;
    NTSTATUS status = AuxKlibGetSystemFirmwareTable('ACPI', 'YHGP', &firmware, sizeof(firmware), &size);
    if (!NT_SUCCESS(status))
        return status;

    const UCHAR *table = firmware.Data;
    if ((size != 36 + PG_V1_BYTES && size != sizeof(firmware)) || Get32(table) != 'YHGP' ||
        Get32(table + 4) != size ||
        RtlCompareMemory(table + 10, "XIAOMIPIANOGHY", 14) != 14)
        return STATUS_DATA_ERROR;

    UCHAR checksum = 0;
    for (ULONG i = 0; i < size; ++i)
        checksum = (UCHAR)(checksum + table[i]);
    if (checksum)
        return STATUS_CRC_ERROR;

    RtlZeroMemory(Handoff, sizeof(*Handoff));
    RtlCopyMemory(Handoff, table + 36, size - 36);
    if (Handoff->Magic != PG_MAGIC || Handoff->Version != table[8] || Handoff->Length != size - 36 ||
        !((Handoff->Version == 1 && Handoff->Length == PG_V1_BYTES) ||
          (Handoff->Version == PG_VERSION && Handoff->Length == sizeof(*Handoff))) ||
        Handoff->EntryEl != 1 ||
        Handoff->FdtState != PgFdtParsed || !Handoff->RmCount || Handoff->RmCount > PG_MAX_RM ||
        !(Handoff->Flags & PgRmApiSupported) ||
        (Handoff->Flags & (PgCandidatesTruncated | PgHypervisorDisabled)))
        return STATUS_NOT_SUPPORTED;
    return STATUS_SUCCESS;
}

NTSTATUS PianoGetFirmwareRmLog(PHYSICAL_ADDRESS *Address, PULONG Size)
{
    PG_HANDOFF handoff;
    NTSTATUS status = ReadHandoff(&handoff);
    if (!NT_SUCCESS(status))
        return status;
    const ULONG length = handoff.RmLogSize;
    const uint64_t base = handoff.RmLogAddress;
    if (!base && !length)
        return STATUS_NOT_FOUND;
    if (length <= 8 || length > PG_MAX_RM_LOG_BYTES || base < 0x80000000ULL ||
        base + length > (1ULL << 32) || (base & 3))
        return STATUS_DATA_ERROR;
    Address->QuadPart = (LONGLONG)base;
    *Size = length;
    return STATUS_SUCCESS;
}

static NTSTATUS ReadPreferred(PIANO_RM_RESULT *Result)
{
    PG_HANDOFF handoff;
    NTSTATUS status = ReadHandoff(&handoff);
    if (!NT_SUCCESS(status))
        return status;

    const PG_RM *selected = NULL;
    for (ULONG i = 0; i < handoff.RmCount; ++i) {
        const PG_RM *entry = &handoff.Rm[i];
        if (!(entry->Flags & PgRmPreferred))
            continue;
        if (selected)
            return STATUS_DUPLICATE_OBJECTID;
        selected = entry;
    }

    if (!selected || selected->Tx == UINT64_MAX || selected->Rx == UINT64_MAX ||
        selected->Tx == selected->Rx)
        return STATUS_NOT_FOUND;

    Result->Tx = selected->Tx;
    Result->Rx = selected->Rx;
    return STATUS_SUCCESS;
}

NTSTATUS PianoCallHvc(uint64_t Function, uint64_t A, uint64_t B, uint64_t C,
                    uint64_t D, uint64_t Output[4])
{
    const uint64_t arguments[5] = {Function, A, B, C, D};
    __try {
        if (Function == 0xc6008065U)
            PianoHvcRun(arguments, Output);
        else
            PianoHvc(arguments, Output);
        return STATUS_SUCCESS;
    } __except (GetExceptionCode() == STATUS_ILLEGAL_INSTRUCTION ||
                GetExceptionCode() == STATUS_PRIVILEGED_INSTRUCTION ?
                EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return GetExceptionCode();
    }
}

static NTSTATUS CheckGunyah(PIANO_RM_RESULT *Result)
{
    uint64_t response[4];
    Result->Stage = ProbeArchitecture;
    Result->El = PianoCurrentEl();
    if (Result->El != 1)
        return STATUS_NOT_SUPPORTED;

    Result->Stage = ProbeUid;
    NTSTATUS status = PianoCallHvc(PIANO_GUNYAH_UID, 0, 0, 0, 0, response);
    if (!NT_SUCCESS(status))
        return status;
    if ((uint32_t)response[0] != 0xcd8fd5c1U || (uint32_t)response[1] != 0xdb5f53a4U ||
        (uint32_t)response[2] != 0x36ce6592U || (uint32_t)response[3] != 0x145f3d67U)
        return STATUS_NOT_SUPPORTED;

    Result->Stage = ProbeApi;
    status = PianoCallHvc(PIANO_GUNYAH_IDENTIFY, 0, 0, 0, 0, response);
    if (!NT_SUCCESS(status))
        return status;
    Result->Api = response[0];
    if ((response[0] & 0xffffU) != 0x8001U || !(response[1] & 4U))
        return STATUS_NOT_SUPPORTED;
    return STATUS_SUCCESS;
}

static VOID WaitBriefly(VOID)
{
    LARGE_INTEGER interval;
    interval.QuadPart = PG_RETRY_100NS;
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

static NTSTATUS SendRequest(PIANO_RM_RESULT *Result, UCHAR *Buffer, uint32_t Message, USHORT Argument)
{
    Result->Stage = ProbeSend;
    Buffer[0] = 0x21;
    Buffer[1] = 1;
    Put16(Buffer + 2, (uint16_t)Result->Sequence);
    Put32(Buffer + 4, Message);
    ULONG size = 8;
    if (Message != PIANO_RM_GET_VMID) {
        Put16(Buffer + 8, Argument);
        Put16(Buffer + 10, 0);
        size += 4;
    }

    const uint64_t start = KeQueryInterruptTime();
    do {
        uint64_t reply[4];
        ++Result->SendAttempts;
        NTSTATUS status = PianoCallHvc(PIANO_GUNYAH_SEND, Result->Tx, size, (uintptr_t)Buffer, 1, reply);
        if (!NT_SUCCESS(status))
            return status;
        Result->SendResult = reply[0];
        if (!reply[0])
            return STATUS_SUCCESS;
        if (reply[0] != PG_QUEUE_FULL)
            return STATUS_DEVICE_PROTOCOL_ERROR;
        WaitBriefly();
    } while (KeQueryInterruptTime() - start < PG_DEADLINE_100NS);
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS ReceiveReply(PIANO_RM_RESULT *Result, UCHAR *Buffer, uint32_t Message)
{
    Result->Stage = ProbeReceive;
    const uint64_t start = KeQueryInterruptTime();
    do {
        uint64_t reply[4];
        ++Result->ReceiveAttempts;
        NTSTATUS status = PianoCallHvc(PIANO_GUNYAH_RECEIVE, Result->Rx, (uintptr_t)Buffer, PIANO_RM_PACKET, 0, reply);
        if (!NT_SUCCESS(status))
            return status;
        Result->ReceiveResult = reply[0];
        if (reply[0] == PG_QUEUE_EMPTY) {
            WaitBriefly();
            continue;
        }
        if (reply[0])
            return STATUS_DEVICE_PROTOCOL_ERROR;
        if (reply[1] < 8 || reply[1] > PIANO_RM_PACKET || Buffer[0] != 0x21)
            return STATUS_DATA_ERROR;

        if ((Buffer[1] & 3) == 3) {
            ++Result->NotificationPackets;
            continue;
        }
        if (Get16(Buffer + 2) != Result->Sequence || Get32(Buffer + 4) != Message) {
            ++Result->OtherPackets;
            continue;
        }

        Result->Stage = ProbeReply;
        Result->ReplyLength = (uint32_t)reply[1];
        if (Buffer[1] != 2 || reply[1] < 12)
            return STATUS_DATA_ERROR;
        Result->RmError = Get32(Buffer + 8);
        if (Result->RmError)
            return STATUS_REQUEST_NOT_ACCEPTED;
        if (Message == PIANO_RM_DEALLOC) {
            if (reply[1] != 12)
                return STATUS_DATA_ERROR;
            Result->Stage = ProbeComplete;
            return STATUS_SUCCESS;
        }
        if (reply[1] != 16 || Get16(Buffer + 14))
            return STATUS_DATA_ERROR;

        uint16_t vmid = Get16(Buffer + 12);
        if (!vmid || vmid == UINT16_MAX)
            return STATUS_DATA_ERROR;
        Result->Vmid = vmid;
        Result->Stage = ProbeComplete;
        return STATUS_SUCCESS;
    } while (KeQueryInterruptTime() - start < PG_DEADLINE_100NS);
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS Exchange(PIANO_RM_RESULT *Result, UCHAR *Buffer, uint32_t Message, USHORT Argument)
{
    Result->SendResult = Result->ReceiveResult = UINT64_MAX;
    NTSTATUS status = SendRequest(Result, Buffer, Message, Argument);
    if (NT_SUCCESS(status))
        status = ReceiveReply(Result, Buffer, Message);
    return status;
}

static uint16_t NextSequence(uint32_t Current)
{
    const uint16_t next = (uint16_t)(Current + 1);
    return next ? next : 1;
}

static NTSTATUS CheckGuestVmid(PIANO_RM_RESULT *Result, UCHAR *Buffer)
{
    PIANO_RM_RESULT transaction = {
        .Tx = Result->Tx, .Rx = Result->Rx, .Sequence = NextSequence(Result->Sequence)
    };
    NTSTATUS status = Exchange(&transaction, Buffer, PIANO_RM_ALLOC, 0);
    Result->AllocateStatus = (uint32_t)status;
    Result->AllocateRmError = transaction.RmError;
    Result->AllocateReplyLength = transaction.ReplyLength;
    if (!NT_SUCCESS(status))
        return status;

    if (transaction.Vmid == Result->Vmid || transaction.Vmid == 0xffU) {
        Result->AllocateStatus = STATUS_DATA_ERROR;
        return STATUS_DATA_ERROR;
    }
    Result->GuestVmid = transaction.Vmid;

    transaction = (PIANO_RM_RESULT){
        .Tx = Result->Tx, .Rx = Result->Rx, .Sequence = NextSequence(transaction.Sequence)
    };
    status = Exchange(&transaction, Buffer, PIANO_RM_DEALLOC, (USHORT)Result->GuestVmid);
    Result->ReleaseStatus = (uint32_t)status;
    Result->ReleaseRmError = transaction.RmError;
    Result->ReleaseReplyLength = transaction.ReplyLength;
    return status;
}

NTSTATUS PianoVerifyTransport(PIANO_RM_RESULT *Result)
{
    Result->Stage = ProbeFirmware;
    NTSTATUS status = ReadPreferred(Result);
    return NT_SUCCESS(status) ? CheckGunyah(Result) : status;
}

static NTSTATUS RunProbe(PIANO_RM_RESULT *Result)
{
    NTSTATUS status = PianoVerifyTransport(Result);
    if (!NT_SUCCESS(status))
        return status;

    UCHAR *buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED, PIANO_RM_PACKET, PG_POOL_TAG);
    if (!buffer)
        return STATUS_INSUFFICIENT_RESOURCES;
    Result->Sequence = NextSequence(KeQueryPerformanceCounter(NULL).LowPart);
    status = Exchange(Result, buffer, PIANO_RM_GET_VMID, 0);
    if (NT_SUCCESS(status) && Result->Lifecycle)
        status = CheckGuestVmid(Result, buffer);
    ExFreePoolWithTag(buffer, PG_POOL_TAG);
    return status;
}

static NTSTATUS Complete(PIRP Irp, NTSTATUS Status, ULONG_PTR Size)
{
    Irp->IoStatus.Status = Status;
    Irp->IoStatus.Information = Size;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return Status;
}

static NTSTATUS OpenClose(PDEVICE_OBJECT Device, PIRP Irp)
{
    UNREFERENCED_PARAMETER(Device);
    PIO_STACK_LOCATION request = IoGetCurrentIrpStackLocation(Irp);
    if (request->MajorFunction == IRP_MJ_CLEANUP)
        PgVsockCleanup(request->FileObject);
    return Complete(Irp, STATUS_SUCCESS, 0);
}

static NTSTATUS DeviceControl(PDEVICE_OBJECT Device, PIRP Irp)
{
    UNREFERENCED_PARAMETER(Device);

    PIO_STACK_LOCATION request = IoGetCurrentIrpStackLocation(Irp);
    const ULONG control = request->Parameters.DeviceIoControl.IoControlCode;
    if (Irp->RequestorMode != UserMode || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return Complete(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);

    const ULONG input = request->Parameters.DeviceIoControl.InputBufferLength;
    const ULONG output = request->Parameters.DeviceIoControl.OutputBufferLength;
    if (control == PG_GPU_WINDOW_IOCTL || control == PG_GPU_RELEASE_IOCTL) {
        if (input || (control == PG_GPU_WINDOW_IOCTL ? output < sizeof(PG_GPU_WINDOW) : output != 0))
            return Complete(Irp, STATUS_INVALID_BUFFER_SIZE, 0);
        if (IoGetRequestorProcess(Irp) != PsGetCurrentProcess())
            return Complete(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
        if (control == PG_GPU_RELEASE_IOCTL)
            return Complete(Irp, PianoGpuRelease(), 0);
        NTSTATUS status = PianoGpuWindow(Irp->AssociatedIrp.SystemBuffer);
        return Complete(Irp, status, NT_SUCCESS(status) ? sizeof(PG_GPU_WINDOW) : 0);
    }
    if (control == PG_GPU_ENABLE_IOCTL || control == PG_GPU_READ_IOCTL || control == PG_GPU_REPLY_IOCTL ||
        control == PG_GPU_PIXELS_IOCTL) {
        if (IoGetRequestorProcess(Irp) != PsGetCurrentProcess())
            return Complete(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
        ULONG returned = 0;
        NTSTATUS status = PianoGpuRendererControl(control, Irp->AssociatedIrp.SystemBuffer, input, output, &returned);
        return Complete(Irp, status, returned);
    }
    if (control == PG_DISPLAY_STATUS || control == PG_DISPLAY_FRAME || control == PG_DISPLAY_INPUT ||
        control == PG_DISPLAY_SERIAL) {
        ULONG returned = 0;
        NTSTATUS status = PianoDisplayControl(control, Irp->AssociatedIrp.SystemBuffer, input, output, &returned);
        return Complete(Irp, status, returned);
    }
    if (control == PG_VSOCK_CONNECT || control == PG_VSOCK_WRITE || control == PG_VSOCK_READ ||
        control == PG_VSOCK_CLOSE || control == PG_VSOCK_STATE) {
        ULONG returned = 0;
        NTSTATUS status = PgVsockControl(request->FileObject, control, Irp->AssociatedIrp.SystemBuffer,
                                        input, output, &returned);
        return Complete(Irp, status, returned);
    }
    if (control == PG_GUEST_IOCTL) {
        if (input < sizeof(PG_GUEST_REQUEST) || input > PG_ANDROID_INPUT_LIMIT ||
            output < sizeof(PG_GUEST_RESULT))
            return Complete(Irp, STATUS_INVALID_BUFFER_SIZE, 0);
        if (InterlockedCompareExchange(&Started, 1, 0))
            return Complete(Irp, STATUS_DEVICE_BUSY, 0);
        PG_GUEST_RESULT *guest = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*guest), 'rGgP');
        if (!guest)
            return Complete(Irp, STATUS_INSUFFICIENT_RESOURCES, 0);
        guest->Version = 1;
        guest->Size = sizeof(*guest);
        guest->NtStatus = (uint32_t)PianoRunGuest(Irp->AssociatedIrp.SystemBuffer, input, guest, Irp);
        RtlCopyMemory(Irp->AssociatedIrp.SystemBuffer, guest, sizeof(*guest));
        ExFreePoolWithTag(guest, 'rGgP');
        return Complete(Irp, STATUS_SUCCESS, sizeof(PG_GUEST_RESULT));
    }

    if ((control != PIANO_RM_IOCTL && control != PIANO_RM_LIFECYCLE_IOCTL) || input)
        return Complete(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    if (output < sizeof(PIANO_RM_RESULT))
        return Complete(Irp, STATUS_BUFFER_TOO_SMALL, 0);
    if (InterlockedCompareExchange(&Started, 1, 0))
        return Complete(Irp, STATUS_DEVICE_BUSY, 0);

    PIANO_RM_RESULT *result = Irp->AssociatedIrp.SystemBuffer;
    RtlZeroMemory(result, sizeof(*result));
    result->Version = PIANO_RM_REPLY_VERSION;
    result->Length = sizeof(*result);
    result->SendResult = result->ReceiveResult = UINT64_MAX;
    result->Lifecycle = control == PIANO_RM_LIFECYCLE_IOCTL;
    result->AllocateStatus = result->ReleaseStatus = UINT32_MAX;
    result->Status = (uint32_t)RunProbe(result);
    return Complete(Irp, STATUS_SUCCESS, sizeof(*result));
}

static VOID Unload(PDRIVER_OBJECT Driver)
{
    IoDeleteSymbolicLink((PUNICODE_STRING)&LinkName);
    if (Driver->DeviceObject)
        IoDeleteDevice(Driver->DeviceObject);
}

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING RegistryPath)
{
    UNREFERENCED_PARAMETER(RegistryPath);
    NTSTATUS status = AuxKlibInitialize();
    if (!NT_SUCCESS(status))
        return status;
    PianoDisplayInitialize();
    PianoGpuInitialize();

    PDEVICE_OBJECT device;
    status = IoCreateDeviceSecure(Driver, 0, (PUNICODE_STRING)&DeviceName, FILE_DEVICE_UNKNOWN,
                                  FILE_DEVICE_SECURE_OPEN, FALSE, &AdminSystem, &ProbeClass, &device);
    if (!NT_SUCCESS(status))
        return status;

    status = IoCreateSymbolicLink((PUNICODE_STRING)&LinkName, (PUNICODE_STRING)&DeviceName);
    if (!NT_SUCCESS(status)) {
        IoDeleteDevice(device);
        return status;
    }

    Driver->DriverUnload = Unload;
    Driver->MajorFunction[IRP_MJ_CREATE] = OpenClose;
    Driver->MajorFunction[IRP_MJ_CLOSE] = OpenClose;
    Driver->MajorFunction[IRP_MJ_CLEANUP] = OpenClose;
    Driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = DeviceControl;
    device->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}
