#pragma once
// NVIDIA's side of the conversation: registers, messages and structures, only the parts that are used.
// Names and layouts come from NVIDIA's open-gpu-kernel-modules, release 570.190 (MIT).

//
// Registers, offsets in BAR0
//
#define REG_WPR2_ADDR_LO        0x1fa824 // 4KB units, where the protected region with the GSP's firmware starts
#define REG_BAR1_BLOCK          0x001704
#define REG_VF_BAR1_BLOCK_LOW   0xb80f60
#define REG_MMU_INVALIDATE      0xb830b0
#define REG_THERM_I2CS_SCRATCH  0xad00bc // 0xff once the card is out of reset
#define REG_GSP_MAILBOX0        0x110040
#define REG_GSP_HWCFG2          0x1100f4
#define GSP_HWCFG2_LOCKDOWN     (1 << 13)
#define REG_GSP_QUEUE_HEAD      0x110c00
#define REG_FSP_EMEMC           0x8f2ac0
#define REG_FSP_EMEMD           0x8f2ac4
#define REG_FSP_QUEUE_HEAD      0x8f2c00
#define REG_FSP_QUEUE_TAIL      0x8f2c04
#define REG_FSP_MSGQ_HEAD       0x8f2c80
#define REG_FSP_MSGQ_TAIL       0x8f2c84
#define REG_VF_INTR_TOP_EN_SET  0xb81608
#define REG_VF_INTR_TOP_EN_CLR  0xb81610
#define REG_VF_INTR_LEAF4       0xb81010
#define REG_VF_INTR_LEAF4_EN    0xb81210
#define REG_VF_INTR_TRIGGER     0xb81640
#define REG_DOORBELL            0xbb0090

//
// Object classes and methods
//
#define CLASS_ROOT              0x0000
#define CLASS_DEVICE            0x0080
#define CLASS_SUBDEVICE         0x2080
#define CLASS_VASPACE           0x90f1
#define CLASS_CHANNEL_GROUP     0xa06c
#define CLASS_CONTEXT_SHARE     0x9067
#define CLASS_CHANNEL           0xc96f // BLACKWELL_CHANNEL_GPFIFO_A
#define CLASS_COMPUTE           0xcec0 // BLACKWELL_COMPUTE_B
#define CLASS_COPY              0xcab5 // BLACKWELL_DMA_COPY_B

#define CTRL_PERF_BOOST         0x2080200a
#define CTRL_PROMOTE_CONTEXT    0x2080012b
#define CTRL_CONTEXT_SIZES      0x20800a32
#define CTRL_COPY_RESERVED_PDES 0x90f10106
#define CTRL_CHANNEL_SCHEDULE   0xa06c0101
#define CTRL_CHANNEL_TOKEN      0xc36f0108

#define SUBCHANNEL_COMPUTE 1
#define SUBCHANNEL_COPY    4

#define METHOD_SET_OBJECT                  0x0000
#define METHOD_SEM_ADDR_LO                 0x005c
#define SEM_ACQUIRE_GEQ_64                 0x01000003
#define SEM_RELEASE_WFI_64                 0x01100001
#define METHOD_SET_SHARED_MEMORY_WINDOW    0x02a0
#define METHOD_SEND_PCAS                   0x02b4
#define METHOD_SEND_SIGNALING_PCAS2        0x02c0
#define METHOD_SET_LOCAL_MEMORY_WINDOW     0x07b0
#define METHOD_INVALIDATE_SHADER_CACHES    0x1698
#define METHOD_COPY_SET_SEMAPHORE          0x0240
#define METHOD_COPY_LAUNCH                 0x0300
#define COPY_LAUNCH_PITCH                  0x182
#define COPY_LAUNCH_RELEASE                0x00c
#define METHOD_COPY_OFFSET_IN              0x0400
#define METHOD_COPY_LINE_LENGTH            0x0418

//
// Boot
//
#pragma pack(push, 1)
struct fsp_boot_message // "chain of trust": where the GSP's first firmware is and how it's signed
{
    u32 TransportHeader;
    u32 MessageHeader;
    u16 Version;
    u16 Size;
    u64 FirmwareAddress;
    u64 FrtsSysmemOffset;
    u32 FrtsSysmemSize;
    u64 FrtsVidmemOffset;
    u32 FrtsVidmemSize;
    u32 Hash[12];
    u32 PublicKey[96];
    u32 Signature[96];
    u64 BootArgsAddress;
};
#pragma pack(pop)

struct gsp_fmc_boot_params
{
    u32 RegKeys, Pad0;
    u32 MetaTarget;
    u32 MetaSize;
    u64 MetaAddress;
    u64 WprCarveoutOffset;
    u32 WprCarveoutSize;
    u32 IsGspRmBoot;
    u32 ArgsTarget, Pad1;
    u64 ArgsAddress;
    u64 Spdm[3];
};

struct gsp_wpr_meta // describes the firmware and how to lay out the protected region
{
    u64 Magic, Revision;
    u64 ImageAddress, ImageSize;
    u64 BootloaderAddress, BootloaderSize;
    u64 BootloaderCodeOffset, BootloaderDataOffset, BootloaderManifestOffset;
    u64 SignatureAddress, SignatureSize;
    u64 RsvdStart, NonWprHeapOffset, NonWprHeapSize;
    u64 WprStart, HeapOffset, HeapSize;
    u64 FwOffset, BootBinOffset;
    u64 FrtsOffset, FrtsSize;
    u64 WprEnd, FbSize;
    u64 VgaWorkspaceOffset, VgaWorkspaceSize;
    u64 BootCount;
    u8 Unused[0xf4 - 26*8];
    u32 PmuReservedSize;
    u64 Verified;
};

struct gsp_libos_region { u64 ID, Address, Size; u8 Kind, Location, Pad[6]; };
#define LIBOS_LOCATION_SYSMEM 1
#define LIBOS_LOCATION_FB     2

struct gsp_rm_arguments
{
    u64 QueuesAddress;
    u32 PageCount, Pad0;
    u64 CommandQueueOffset, StatusQueueOffset;
    u64 Pad1[2];
    u64 DmemStack;
    u64 Pad2[2];
};

//
// Messages
//
#define RPC_FREE                0x0a
#define RPC_SET_PAGE_DIRECTORY  0x36
#define RPC_SET_SYSTEM_INFO     0x48
#define RPC_SET_REGISTRY        0x49
#define RPC_CONTROL             0x4c
#define RPC_ALLOC               0x67
#define RPC_EVENT_INIT_DONE     0x1001
#define RPC_EVENT_FAULT         0x1005
#define RPC_EVENT_ERROR_LOG     0x1006

struct queue_header { u32 Version, Size, MessageSize, MessageCount, WritePointer, Flags, ReadPointerOffset, EntryOffset, ReadPointer; };

struct rpc_message // always one 4KB page here
{
    u8 AuthTag[16], Aad[16];
    u32 Checksum, Sequence, PageCount, Pad;

    u32 HeaderVersion, Signature;
    u32 Length; // from HeaderVersion on
    u32 Function, Result, ResultPrivate, RpcSequence, Spare;

    u8 Payload[4096 - 80];
};

struct rpc_alloc   { u32 Client, Parent, Object, Class, Status, ParamsSize, Flags, Pad; };
struct rpc_control { u32 Client, Object, Command, Status, ParamsSize, Flags; };
struct rpc_set_page_directory
{
    u32 Client, Device, Pasid, Pad;
    u64 Address;
    u32 EntryCount, Flags, VASpace, ChannelID, SubdeviceID, ParamsPasid;
};

struct system_info
{
    u64 Bar0, Bar1, Bar3;
    u8 Pad0[0x48 - 0x18];
    u64 MaxUserVA;
    u32 ConfigMirrorBase, ConfigMirrorSize, DeviceID, SubsystemID, RevisionID;
    u8 Pad1[0x348 - 0x64];
    u8 IsPassthrough;
    u8 Pad2[928 - 0x349];
};

struct memory_desc { u64 Base, Size; u32 AddressSpace, CacheAttributes; };
#define ADDRESS_SPACE_FB 2

struct params_client { u8 Zero[120]; };
struct params_device { u32 DeviceID, ClientShare; u8 Pad[48]; };
struct params_subdevice { u32 SubdeviceID; };
struct params_vaspace { u32 Index, Flags; u64 Size, StartInternal, LimitInternal; u32 BigPageSize, Pad; u64 Base; };
struct params_channel_group { u32 Pad0[3], EngineType, Pad1; };
struct params_context_share { u32 VASpace, Flags, SubcontextID; };
struct params_channel
{
    u32 ObjectError, ObjectBuffer;
    u64 FifoAddress;
    u32 FifoEntries, Flags, ContextShare, VASpace;
    u32 UserdHandle[8];
    u64 UserdOffset[8];
    u32 EngineType, ChannelID, SubdeviceID, ObjectEccError;
    memory_desc Instance, Userd, Ramfc, MethodBuffer;
    u32 HPhysChannelGroup, InternalFlags;
    memory_desc ErrorNotifier, EccErrorNotifier;
    u8 Pad[368 - 0x128];
};
struct params_reserved_pdes
{
    u32 SubDevice, SubDeviceID;
    u64 PageSize, AddressLow, AddressHigh;
    u32 LevelCount, Pad;
    struct { u64 Address, Size; u32 Aperture; u8 PageShift, Pad[3]; } Levels[6];
};
struct params_context_sizes { struct { struct { u32 Size, Alignment; } Buffer[26]; } Engine[8]; };
struct promote_entry { u64 Physical, Virtual, Size; u32 Attributes; u16 ID; u8 Initialize, NonMapped; };
struct params_promote_context
{
    u32 EngineType, Client, ChannelID, ChannelClient, ChannelObject, VirtualMemory;
    u64 VirtualAddress, Size;
    u32 EntryCount, Pad;
    promote_entry Entries[16];
};
struct params_perf_boost { u32 Flags, Duration; };

// GB202 compute launch descriptor: a 384 byte bit field, QMD version 5. (high bit, low bit)
#define QMD_SIZE 384
#define QMD_QMD_GROUP_ID                 149, 144
#define QMD_QMD_TYPE                     153, 151
#define QMD_SASS_VERSION                 455, 448
#define QMD_API_VISIBLE_CALL_LIMIT       456, 456
#define QMD_SAMPLER_INDEX                457, 457
#define QMD_MAJOR_VERSION                471, 468
#define QMD_INVALIDATE_CACHES            475, 472
#define QMD_CWD_MEMBAR_TYPE              625, 624
#define QMD_PROGRAM_ADDRESS_LOWER        1055, 1024
#define QMD_PROGRAM_ADDRESS_UPPER        1076, 1056
#define QMD_PROGRAM_PREFETCH_SIZE        1085, 1077
#define QMD_THREADS_X                    1103, 1088
#define QMD_THREADS_Y                    1119, 1104
#define QMD_THREADS_Z                    1127, 1120
#define QMD_REGISTER_COUNT               1136, 1128
#define QMD_BARRIER_COUNT                1141, 1137
#define QMD_MIN_SM_SHARED_MEMORY         1168, 1163
#define QMD_MAX_SM_SHARED_MEMORY         1174, 1169
#define QMD_TARGET_SM_SHARED_MEMORY      1180, 1175
#define QMD_GRID_X                       1279, 1248
#define QMD_GRID_Y                       1295, 1280
#define QMD_GRID_Z                       1327, 1312
#define QMD_CONSTANT_BUFFER0_LOWER       1375, 1344
#define QMD_CONSTANT_BUFFER0_UPPER       1394, 1376
#define QMD_CONSTANT_BUFFER0_SIZE        1407, 1395
#define QMD_CONSTANT_BUFFER0_VALID       1856, 1856
#define QMD_CONSTANT_BUFFER0_INVALIDATE  1859, 1859
#define QMD_PROGRAM_PREFETCH_LOWER       1919, 1888
#define QMD_PROGRAM_PREFETCH_UPPER       1936, 1920
