/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <stdint.h>

#define PIANO_RM_IOCTL 0x00226000U
#define PIANO_RM_LIFECYCLE_IOCTL 0x00226004U
#define PIANO_RM_REPLY_VERSION 2U
#define PIANO_GUNYAH_UID 0x8600ff01U
#define PIANO_GUNYAH_IDENTIFY 0xc6008000U
#define PIANO_GUNYAH_SEND 0xc600801bU
#define PIANO_GUNYAH_RECEIVE 0xc600801cU
#define PIANO_RM_ALLOC 0x56000001U
#define PIANO_RM_DEALLOC 0x56000002U
#define PIANO_RM_GET_VMID 0x56000024U
#define PIANO_RM_PACKET 240U

enum ProbeStages {
    ProbeFirmware = 1, ProbeArchitecture, ProbeUid, ProbeApi, ProbeSend,
    ProbeReceive, ProbeReply, ProbeComplete
};

typedef struct {
    uint32_t Version, Length, Stage, Status;
    uint32_t El, Sequence, SendAttempts, ReceiveAttempts;
    uint64_t Tx, Rx, SendResult, ReceiveResult, Api;
    uint32_t RmError, Vmid, NotificationPackets, OtherPackets;
    uint32_t ReplyLength, Reserved;
    uint32_t Lifecycle, GuestVmid;
    uint32_t AllocateStatus, AllocateRmError, AllocateReplyLength;
    uint32_t ReleaseStatus, ReleaseRmError, ReleaseReplyLength;
} PIANO_RM_RESULT;

_Static_assert(sizeof(PIANO_RM_RESULT) == 128, "Probe ABI");
