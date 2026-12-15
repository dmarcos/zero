// A driver for one GPU: GB202 (RTX 5090), behind a USB bridge, doing one thing: launching a compute shader
// and getting the pixels back.
//
// The card runs its own operating system, NVIDIA's GSP firmware. We load it, then ask it with messages to
// set up a channel: a ring of command buffers the GPU executes. After that it isn't involved any more.
//
// The GPU can't see the Mac's memory. All it can reach is its own VRAM and the bridge's 512KB of SRAM.

#include "zero_gpu.h"
#include "zero_shader.h"

#define BUS_BAR0 0x10000000ull
#define BUS_BAR1 0x800000000ull
#define BUS_BAR3 0x1000000000ull
#define GPU_BUS 2
#define BRIDGE_PORT_BUS 1 // the bridge's downstream port, the GPU's end of the link

#define BUS_SRAM         0x200000ull
#define BUS_STATUS_PAGE  0x820000ull // 4KB, we read it at 0xA000
#define XDATA_STATUS_PAGE 0xA000
#define BUS_COMPLETION   0x82200cull // a write here starts the bulk read that was armed

// The GPU's address space. Two linear maps of 512MB pages, that's all there is to it.
#define VA_VRAM     0x2000000000ull
#define VA_BUS      0x3000000000ull
#define VA_RESERVED 0x1000000000ull // 512MB for the firmware
#define VA_SHARED_WINDOW 0x729400000000ull
#define VA_LOCAL_WINDOW  0x729300000000ull

#define PAGE 4096

static_assert(sizeof(fsp_boot_message) == 868, "");
static_assert(sizeof(gsp_fmc_boot_params) == 80, "");
static_assert(sizeof(gsp_wpr_meta) == 256, "");
static_assert(sizeof(gsp_rm_arguments) == 72, "");
static_assert(sizeof(rpc_message) == 4096, "");
static_assert(sizeof(rpc_set_page_directory) == 48, "");
static_assert(sizeof(system_info) == 928, "");
static_assert(sizeof(params_vaspace) == 48, "");
static_assert(sizeof(params_channel) == 368, "");
static_assert(sizeof(params_reserved_pdes) == 184, "");
static_assert(sizeof(params_context_sizes) == 1664, "");
static_assert(sizeof(params_promote_context) == 560, "");

// SRAM pages while the GSP boots. Everything the boot ROM reads has to be in here.
#define BOOT_FIRMWARE 0   // first the FMC, then the bootloader. up to 49 pages
#define BOOT_RADIX0   52
#define BOOT_RADIX1   53
#define BOOT_RADIX2   54
#define BOOT_SIGNATURE 56
#define BOOT_META     57  // + the boot parameters
#define BOOT_RING     64
#define BOOT_RING_PAGES 64

// SRAM pages after that. The first 256KB are for pixels.
#define PIXEL_CHUNK_SIZE Kilobytes(256)
#define RUN_COMMAND_HEADER 64
#define RUN_PAGE_LIST      65
#define RUN_LIBOS          66
#define RUN_RM_ARGUMENTS   67
#define RUN_COMMANDS       68
#define RUN_COMMAND_COUNT  20
#define RUN_STATUS         (RUN_COMMANDS + RUN_COMMAND_COUNT) // starts a 16KB slot, so writing commands can't touch it
#define RUN_STATUS_COUNT   31

#define GSP_CLIENT  0xc1e00004 // the firmware's own client, it needs a context to learn the initial state from
#define USER_CLIENT 0xc1000000

#define FIFO_ENTRIES 512

struct gpu_firmware { u8 *Data; u32 Size; };

struct gpu
{
    u8 Sram[Kilobytes(512)];     // what we wrote there
    u8 SramRead[Kilobytes(512)];
    u32 CommandSequence;
    b32 InterruptSetUp;

    u64 VramUsed;
    u32 NextHandle;
    u32 Subdevice;

    u64 Fifo;       // ring, then the user control page (GPPut) after it
    u32 FifoPut;
    u32 DoorbellToken;

    u64 Frame;      // launch descriptor, constants and commands of the current frame
    u64 Go;         // the GPU waits on this before it copies the next chunk of pixels
    u64 Scratch;
    u64 GoValue;
    u64 Program;
    shader_header Shader;
    u64 Pixels;
    u32 PixelsSize;
};
global_variable gpu GlobalGPU;

internal void
Fail(char const *Format, ...)
{
    va_list Args;
    va_start(Args, Format);
    fprintf(stderr, "zero: ");
    vfprintf(stderr, Format, Args);
    fprintf(stderr, "\n");
    va_end(Args);
    exit(1);
}

//
// Registers and VRAM
//

internal u32
RegRead(u32 Register)
{
    u32 Result = 0xffffffff;
    if(!PCIeRequest(0x20, BUS_BAR0 + Register, &Result, 4)) Result = 0xbadf0000;
    return Result;
}
internal void RegWrite(u32 Register, u32 Value) { PCIeRequest(0x60, BUS_BAR0 + Register, &Value, 4); }

internal void
VramWrite(u64 Address, void *Data, u32 Size)
{
    if(!PCIeMemoryWrite(BUS_BAR1 + Address, Data, Size)) Fail("VRAM write failed");
}

internal u64
VramAllocate(u64 Size, b32 Clear = false, u64 Alignment = PAGE)
{
    u64 Result = AlignUp(GlobalGPU.VramUsed, Alignment);
    GlobalGPU.VramUsed = Result + AlignUp(Size, PAGE);
    if(Clear)
    {
        void *Zero = calloc(1, AlignUp(Size, PAGE));
        VramWrite(Result, Zero, AlignUp(Size, PAGE));
        free(Zero);
    }
    return Result;
}

//
// Firmware files
//

internal gpu_firmware
ElfSection(gpu_firmware File, char const *Name)
{
    gpu_firmware Result = {};
    u8 *Base = File.Data;
    b32 Is64 = (Base[4] == 2);
    u64 Table = Is64 ? *(u64 *)(Base + 0x28) : *(u32 *)(Base + 0x20);
    u16 EntrySize = *(u16 *)(Base + (Is64 ? 0x3a : 0x2e));
    u16 Count = *(u16 *)(Base + (Is64 ? 0x3c : 0x30));
    u16 NamesIndex = *(u16 *)(Base + (Is64 ? 0x3e : 0x32));
    #define SectionOffset(Index) (Is64 ? *(u64 *)(Base + Table + (Index)*EntrySize + 0x18) : *(u32 *)(Base + Table + (Index)*EntrySize + 0x10))
    #define SectionSize(Index)   (Is64 ? *(u64 *)(Base + Table + (Index)*EntrySize + 0x20) : *(u32 *)(Base + Table + (Index)*EntrySize + 0x14))
    char *Names = (char *)Base + SectionOffset(NamesIndex);
    for(u32 Index = 0; Index < Count; ++Index)
    {
        if(strcmp(Names + *(u32 *)(Base + Table + Index*EntrySize), Name) == 0)
        {
            Result.Data = Base + SectionOffset(Index);
            Result.Size = (u32)SectionSize(Index);
        }
    }
    if(!Result.Data) Fail("section %s is missing from a firmware or shader file", Name);
    return Result;
}

//
// PCIe
//

internal void
PCIeSetLinkSpeed(u32 Generation)
{
    PCIeConfigWrite(BRIDGE_PORT_BUS, 0xb0, (PCIeConfigRead(BRIDGE_PORT_BUS, 0xb0, 2) & ~0xf) | Generation, 2);
    PCIeConfigWrite(BRIDGE_PORT_BUS, 0x90, PCIeConfigRead(BRIDGE_PORT_BUS, 0x90, 2) | 0x20, 2); // retrain
    usleep(100000);
}

internal void
PCIeSetup(void)
{
    BridgePowerCycleSlot();

    // the two ports of the bridge pass everything from BAR0 up on
    for(u32 Bus = 0; Bus < GPU_BUS; ++Bus)
    {
        PCIeConfigWrite(Bus, 0x18, ((Bus + 1) << 8) | (GPU_BUS << 16));
        PCIeConfigWrite(Bus, 0x20, (BUS_BAR0 >> 16) & 0xffff, 2);
        PCIeConfigWrite(Bus, 0x22, 0xffff, 2);
        PCIeConfigWrite(Bus, 0x24, (BUS_BAR1 >> 16) & 0xffff, 2);
        PCIeConfigWrite(Bus, 0x26, 0xffff, 2);
        PCIeConfigWrite(Bus, 0x28, BUS_BAR1 >> 32);
        PCIeConfigWrite(Bus, 0x2c, 0xffffffff);
        PCIeConfigWrite(Bus, 0x04, 7, 1);
    }

    u32 ID = PCIeConfigRead(GPU_BUS, 0);
    if((ID & 0xffff) != 0x10de) Fail("there's no NVIDIA GPU behind the adapter (%08x)", ID);

    // resizable BAR: all of the VRAM in BAR1
    for(u32 Cap = 0x100; Cap;)
    {
        u32 Header = PCIeConfigRead(GPU_BUS, Cap);
        if((Header & 0xffff) == 0x15)
        {
            u32 Sizes = PCIeConfigRead(GPU_BUS, Cap + 4) >> 4;
            u32 Control = PCIeConfigRead(GPU_BUS, Cap + 8);
            PCIeConfigWrite(GPU_BUS, Cap + 8, (Control & ~0x1f00) | ((31 - __builtin_clz(Sizes)) << 8));
        }
        Cap = Header >> 20;
    }

    PCIeConfigWrite(GPU_BUS, 0x10, (u32)BUS_BAR0);
    PCIeConfigWrite(GPU_BUS, 0x14, (u32)BUS_BAR1);
    PCIeConfigWrite(GPU_BUS, 0x18, BUS_BAR1 >> 32);
    PCIeConfigWrite(GPU_BUS, 0x1c, (u32)BUS_BAR3);
    PCIeConfigWrite(GPU_BUS, 0x20, BUS_BAR3 >> 32);
    PCIeConfigWrite(GPU_BUS, 0x04, 7, 1);

    for(u32 Try = 0; RegRead(REG_THERM_I2CS_SCRATCH) != 0xff; ++Try)
    {
        if(Try == 500) Fail("the GPU doesn't come out of reset");
        usleep(10000);
    }
    u32 Chip = RegRead(0);
    if((Chip >> 20) != 0x1b2) Fail("this GPU isn't a GB202 (%08x)", Chip);
}

//
// Messages to and from the GSP. Two ring buffers of 4KB messages in the SRAM.
//

internal void
GspWriteCommandHeader(void)
{
    if(!SRAMWrite(RUN_COMMAND_HEADER / 4, GlobalGPU.Sram + RUN_COMMAND_HEADER*PAGE, 512)) Fail("SRAM write failed");
}

internal void
RpcSend(u32 Function, void *Header, u32 HeaderSize, void *Params = 0, u32 ParamsSize = 0, b32 Running = true)
{
    gpu *GPU = &GlobalGPU;
    queue_header *Queue = (queue_header *)(GPU->Sram + RUN_COMMAND_HEADER*PAGE);
    u32 PageIndex = RUN_COMMANDS + Queue->WritePointer;
    rpc_message *Message = (rpc_message *)(GPU->Sram + PageIndex*PAGE);

    memset(Message, 0, sizeof(*Message));
    Message->Sequence = GPU->CommandSequence++;
    Message->PageCount = 1;
    Message->HeaderVersion = 3 << 24;
    Message->Signature = 0x43505256; // VRPC
    Message->Length = 32 + HeaderSize + ParamsSize;
    Message->Function = Function;
    Message->Result = Message->ResultPrivate = 0xffffffff;
    memcpy(Message->Payload, Header, HeaderSize);
    if(Params) memcpy(Message->Payload + HeaderSize, Params, ParamsSize);

    u64 Checksum = 0;
    for(u32 Index = 0; Index < PAGE / 8; ++Index) Checksum ^= ((u64 *)Message)[Index];
    Message->Checksum = (u32)(Checksum >> 32) ^ (u32)Checksum;

#if ZERO_TRACE
    printf("gsp <- %04x at %u, %u bytes\n", Function, Queue->WritePointer, Message->Length);
#endif
    Queue->WritePointer = (Queue->WritePointer + 1) % RUN_COMMAND_COUNT;
    if(Running)
    {
        u32 Slot = PageIndex / 4;
        if(!SRAMWrite(Slot, GPU->Sram + Slot*SRAM_SLOT, SRAM_SLOT)) Fail("SRAM write failed");
        GspWriteCommandHeader();
        RegWrite(REG_GSP_QUEUE_HEAD, 0);
    }
}

internal void
SRAMReadBack(u32 Size)
{
    // A bulk read of the SRAM only starts when the GPU writes to the bridge's completion queue. There's no channel
    // yet that could do it, so we point the GPU's message signaled interrupt there and trigger one.
    gpu *GPU = &GlobalGPU;
    if(!GPU->InterruptSetUp)
    {
        u32 Control = PCIeConfigRead(GPU_BUS, 0x4a, 2);
        PCIeConfigWrite(GPU_BUS, 0x4c, (u32)BUS_COMPLETION);
        PCIeConfigWrite(GPU_BUS, 0x50, 0);
        if(Control & 0x80) PCIeConfigWrite(GPU_BUS, 0x54, 0);
        PCIeConfigWrite(GPU_BUS, 0x4a, (Control & ~0x70) | 1, 2);
        GPU->InterruptSetUp = true;
    }
    for(u32 Try = 0; Try < 10; ++Try) // a write by the GSP at the wrong moment breaks it
    {
        SRAMArmRead(Size);
        RegWrite(REG_VF_INTR_TOP_EN_CLR, 4);
        RegWrite(REG_VF_INTR_LEAF4, 4);
        RegWrite(REG_VF_INTR_LEAF4_EN, 4);
        RegWrite(REG_VF_INTR_TOP_EN_SET, 4);
        RegWrite(REG_VF_INTR_TRIGGER, 130);
        if(USBBulkIn(GPU->SramRead, Size, 200)) return;
        USBResetPipes();
    }
    Fail("can't read the GSP's messages");
}

internal rpc_message *
RpcWait(u32 Function)
{
    gpu *GPU = &GlobalGPU;
    queue_header *Queue = (queue_header *)(GPU->Sram + RUN_COMMAND_HEADER*PAGE);
    for(u32 Try = 0; Try < 20000; ++Try)
    {
        u32 WritePointer = 0;
        USBIn(0xE4, XDATA_STATUS_PAGE + offsetof(queue_header, WritePointer), &WritePointer, 4);
        if(WritePointer == Queue->ReadPointer) { usleep(200); continue; }

        u32 PageIndex = RUN_STATUS + Queue->ReadPointer;
        SRAMReadBack(AlignUp((PageIndex + 1)*PAGE, SRAM_SLOT));
        rpc_message *Message = (rpc_message *)(GPU->SramRead + PageIndex*PAGE);
        if(Message->Signature != 0x43505256) Fail("the GSP sent garbage");

        if(Message->Function == RPC_EVENT_ERROR_LOG) fprintf(stderr, "zero: GSP: %.*s\n", (s32)(Message->Length - 44), Message->Payload + 12);
        if(Message->Function == RPC_EVENT_FAULT) fprintf(stderr, "zero: the GPU had a page fault\n");
        if(Message->Result != 0) Fail("message %x failed: %x", Message->Function, Message->Result);

#if ZERO_TRACE
        printf("gsp -> %04x at %u, %u bytes, %u pages, wp %u, result %x\n", Message->Function, Queue->ReadPointer, Message->Length, Message->PageCount, WritePointer, Message->Result);
#endif
        Queue->ReadPointer = (Queue->ReadPointer + Message->PageCount) % RUN_STATUS_COUNT;
        GspWriteCommandHeader();
        if(Message->Function == Function) return Message;
    }
    Fail("the GSP doesn't answer message %x", Function);
    return 0;
}

internal u32
RmAlloc(u32 Client, u32 Parent, u32 Class, void *Params = 0, u32 ParamsSize = 0)
{
    rpc_alloc Alloc = {Client, Parent, GlobalGPU.NextHandle++, Class, 0, ParamsSize};
    RpcSend(RPC_ALLOC, &Alloc, sizeof(Alloc), Params, ParamsSize);
    rpc_alloc *Reply = (rpc_alloc *)RpcWait(RPC_ALLOC)->Payload;
    if(Reply->Status) Fail("can't allocate an object of class %04x: %x", Class, Reply->Status);
    return Alloc.Object;
}

internal void
RmControl(u32 Client, u32 Object, u32 Command, void *Params, u32 ParamsSize, u32 ToleratedStatus = 0)
{
    rpc_control Control = {Client, Object, Command, 0, ParamsSize};
    RpcSend(RPC_CONTROL, &Control, sizeof(Control), Params, ParamsSize);
    rpc_control *Reply = (rpc_control *)RpcWait(RPC_CONTROL)->Payload;
    if(Reply->Status && (Reply->Status != ToleratedStatus)) Fail("control %08x failed: %x", Command, Reply->Status);
    memcpy(Params, Reply + 1, ParamsSize);
}

//
// Boot
//

// The boot ROM wants to copy a 61MB image from "system memory", and we have 512KB. It reads one 4KB page after the
// other at a constant rate, so the page tables repeat the same 64 pages of SRAM over and over, and we refill them
// behind its back, on a schedule. There's no flow control. If macOS gets in the way for too long the signature
// doesn't match and we try again.
#define STREAM_START_US 510.0  // from the moment the protected region is set up to the first page
#define STREAM_PAGE_US  15.771 // per page, with the link at PCIe gen 1
#define STREAM_LEAD_US  350.0  // how early a refill starts

internal r64
GetMicroseconds(void)
{
    local_persist mach_timebase_info_data_t Timebase;
    if(!Timebase.denom) mach_timebase_info(&Timebase);
    return (r64)mach_absolute_time()*Timebase.numer / Timebase.denom / 1000.0;
}

internal void
WaitUntil(r64 Time)
{
    mach_timebase_info_data_t Timebase;
    mach_timebase_info(&Timebase);
    // realtime threads that never sleep get demoted
    if(Time - GetMicroseconds() > 60) mach_wait_until((u64)((Time - 40)*1000.0*Timebase.denom / Timebase.numer));
    while(GetMicroseconds() < Time) {}
}

internal void
SetRealtime(b32 Realtime)
{
    mach_timebase_info_data_t Timebase;
    mach_timebase_info(&Timebase);
    r64 TicksPerUs = 1000.0*Timebase.denom / Timebase.numer;
    thread_time_constraint_policy_data_t Constraint = {(u32)(500*TicksPerUs), (u32)(300*TicksPerUs), (u32)(500*TicksPerUs), 0};
    thread_standard_policy_data_t Standard = {};
    mach_port_t Thread = pthread_mach_thread_np(pthread_self());
    if(Realtime) thread_policy_set(Thread, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&Constraint, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    else thread_policy_set(Thread, THREAD_STANDARD_POLICY, (thread_policy_t)&Standard, THREAD_STANDARD_POLICY_COUNT);
}

internal b32
StreamImage(gpu_firmware Image, u8 *Bootloader, u32 BootloaderSize, u32 MessageSize)
{
    // ring the FSP's bell
    RegWrite(REG_FSP_QUEUE_TAIL, MessageSize - 4);
    RegWrite(REG_FSP_QUEUE_HEAD, 0);

    // the clock starts when the FMC extends the protected region down
    r64 Begin = GetMicroseconds(), Previous = Begin, Start = 0;
    while(!Start)
    {
        r64 Now = GetMicroseconds();
        u32 Value = RegRead(REG_WPR2_ADDR_LO);
        if((Value > 0x1000000) && (Value < 0x7f00000)) Start = 0.5*(Previous + GetMicroseconds());
        if(Now - Begin > 2e6) return false;
        Previous = Now;
    }

    u32 HalfPages = BOOT_RING_PAGES / 2, HalfSize = HalfPages*PAGE;
    u32 HalfCount = (Image.Size + HalfSize - 1) / HalfSize;
    u32 BootloaderDone = 0;
    for(u32 Half = 2; Half < HalfCount; ++Half)
    {
        r64 Go = Start + STREAM_START_US + Half*HalfPages*STREAM_PAGE_US - STREAM_LEAD_US;
        // the bootloader is read after the image, it replaces the FMC in the gaps
        while((BootloaderDone < BootloaderSize) && (GetMicroseconds() < Go - 175))
        {
            SRAMWrite(BootloaderDone / SRAM_SLOT, Bootloader + BootloaderDone, SRAM_SLOT);
            BootloaderDone += SRAM_SLOT;
        }
        WaitUntil(Go);
        SRAMWrite(BOOT_RING / 4 + (Half & 1)*(HalfSize / SRAM_SLOT), Image.Data + (u64)Half*HalfSize, HalfSize);
    }
    return BootloaderDone >= BootloaderSize;
}

internal void
SetupQueues(void)
{
    gpu *GPU = &GlobalGPU;
    memset(GPU->Sram, 0, sizeof(GPU->Sram));
    GPU->CommandSequence = 0;
    GPU->InterruptSetUp = false;

    queue_header *Queue = (queue_header *)(GPU->Sram + RUN_COMMAND_HEADER*PAGE);
    Queue->Size = (RUN_COMMAND_COUNT + 1)*PAGE;
    Queue->MessageSize = PAGE;
    Queue->MessageCount = RUN_COMMAND_COUNT;
    Queue->Flags = 1;
    Queue->ReadPointerOffset = offsetof(queue_header, ReadPointer);
    Queue->EntryOffset = PAGE;

    u64 *Pages = (u64 *)(GPU->Sram + RUN_PAGE_LIST*PAGE);
    u32 PageCount = 0;
    Pages[PageCount++] = BUS_SRAM + RUN_PAGE_LIST*PAGE;
    Pages[PageCount++] = BUS_SRAM + RUN_COMMAND_HEADER*PAGE;
    for(u32 Index = 0; Index < RUN_COMMAND_COUNT; ++Index) Pages[PageCount++] = BUS_SRAM + (RUN_COMMANDS + Index)*PAGE;
    Pages[PageCount++] = BUS_STATUS_PAGE;
    for(u32 Index = 0; Index < RUN_STATUS_COUNT; ++Index) Pages[PageCount++] = BUS_SRAM + (RUN_STATUS + Index)*PAGE;

    gsp_rm_arguments *Arguments = (gsp_rm_arguments *)(GPU->Sram + RUN_RM_ARGUMENTS*PAGE);
    Arguments->QueuesAddress = Pages[0];
    Arguments->PageCount = PageCount;
    Arguments->CommandQueueOffset = PAGE;
    Arguments->StatusQueueOffset = (2 + RUN_COMMAND_COUNT)*PAGE;
    Arguments->DmemStack = 1;

    u64 Logs = VramAllocate(5*Kilobytes(64), true);
    char const *Names[] = {"LOGINIT", "LOGINTR", "LOGRM", "LOGMNOC", "LOGKRNL", "RMARGS"};
    gsp_libos_region *Region = (gsp_libos_region *)(GPU->Sram + RUN_LIBOS*PAGE);
    for(u32 Index = 0; Index < ArrayCount(Names); ++Index, ++Region)
    {
        for(char const *At = Names[Index]; *At; ++At) Region->ID = (Region->ID << 8) | (u8)*At;
        b32 IsLog = (Index < 5);
        Region->Address = IsLog ? (Logs + Index*Kilobytes(64)) : (BUS_SRAM + RUN_RM_ARGUMENTS*PAGE);
        Region->Size = IsLog ? Kilobytes(64) : PAGE;
        Region->Kind = 1;
        Region->Location = IsLog ? LIBOS_LOCATION_FB : LIBOS_LOCATION_SYSMEM;
    }

    // two messages wait in the queue when the firmware starts
    system_info Info = {};
    Info.Bar0 = BUS_BAR0;
    Info.Bar1 = BUS_BAR1;
    Info.Bar3 = BUS_BAR3;
    Info.MaxUserVA = 0x7ffffffff000ull;
    Info.ConfigMirrorBase = 0x92000;
    Info.ConfigMirrorSize = 0x1000;
    Info.DeviceID = PCIeConfigRead(GPU_BUS, 0x00);
    Info.SubsystemID = PCIeConfigRead(GPU_BUS, 0x2c);
    Info.RevisionID = PCIeConfigRead(GPU_BUS, 0x08, 1);
    Info.IsPassthrough = 1;
    RpcSend(RPC_SET_SYSTEM_INFO, &Info, sizeof(Info), 0, 0, false);

    #pragma pack(push, 1)
    struct
    {
        u32 Size, Count;
        struct { u32 NameOffset, Type, Value, Length; } Entries[2];
        char Name0[22], Name1[20];
    } Registry = {sizeof(Registry), 2, {{40, 1, 1, 4}, {62, 1, 1, 4}}, "RMForcePcieConfigSave", "RMSecBusResetEnable"};
    #pragma pack(pop)
    RpcSend(RPC_SET_REGISTRY, &Registry, sizeof(Registry), 0, 0, false);
}

internal b32
GspBoot(gpu_firmware GspFile, gpu_firmware FmcFile, gpu_firmware BootloaderFile)
{
    gpu *GPU = &GlobalGPU;
    local_persist u8 Boot[Kilobytes(512)];
    memset(Boot, 0, sizeof(Boot));

    gpu_firmware Image = ElfSection(GspFile, ".fwimage");
    gpu_firmware Signature = ElfSection(GspFile, ".fwsignature_gb20x");
    gpu_firmware Fmc = ElfSection(FmcFile, "image");

    u32 *BootloaderHeader = (u32 *)BootloaderFile.Data;
    u32 *BootloaderDesc = (u32 *)(BootloaderFile.Data + BootloaderHeader[3]);
    u32 BootloaderSize = BootloaderHeader[5];
    u32 BootloaderPadded = AlignUp(BootloaderSize, SRAM_SLOT);

    // the image and the bootloader in whole slots
    local_persist u8 *PaddedImage, *PaddedBootloader;
    if(!PaddedImage)
    {
        PaddedImage = (u8 *)calloc(1, Image.Size + BOOT_RING_PAGES*PAGE);
        PaddedBootloader = (u8 *)calloc(1, BootloaderPadded);
        memcpy(PaddedImage, Image.Data, Image.Size);
        memcpy(PaddedBootloader, BootloaderFile.Data + BootloaderHeader[4], BootloaderSize);
    }
    Image.Data = PaddedImage;

    memcpy(Boot + BOOT_FIRMWARE*PAGE, Fmc.Data, Fmc.Size);
    memcpy(Boot + BOOT_SIGNATURE*PAGE, Signature.Data, Signature.Size);
    memcpy(Boot + BOOT_RING*PAGE, Image.Data, BOOT_RING_PAGES*PAGE);
    *(u64 *)(Boot + BOOT_RADIX0*PAGE) = BUS_SRAM + BOOT_RADIX1*PAGE;
    for(u32 Index = 0; Index < (Image.Size / PAGE + 511) / 512; ++Index)
        ((u64 *)(Boot + BOOT_RADIX1*PAGE))[Index] = BUS_SRAM + BOOT_RADIX2*PAGE;
    for(u32 Index = 0; Index < 512; ++Index)
        ((u64 *)(Boot + BOOT_RADIX2*PAGE))[Index] = BUS_SRAM + (BOOT_RING + Index % BOOT_RING_PAGES)*PAGE;

    gsp_wpr_meta *Meta = (gsp_wpr_meta *)(Boot + BOOT_META*PAGE);
    Meta->Magic = 0xdc3aae21371a60b3ull;
    Meta->Revision = 1;
    Meta->ImageAddress = BUS_SRAM + BOOT_RADIX0*PAGE;
    Meta->ImageSize = Image.Size;
    Meta->BootloaderAddress = BUS_SRAM + BOOT_FIRMWARE*PAGE;
    Meta->BootloaderSize = BootloaderSize;
    Meta->BootloaderManifestOffset = BootloaderDesc[8];
    Meta->BootloaderDataOffset = BootloaderDesc[10];
    Meta->BootloaderCodeOffset = BootloaderDesc[12];
    Meta->SignatureAddress = BUS_SRAM + BOOT_SIGNATURE*PAGE;
    Meta->SignatureSize = PAGE;
    Meta->NonWprHeapSize = 0x230000;
    Meta->HeapSize = 0x8700000;
    Meta->FrtsSize = 0x100000;
    Meta->VgaWorkspaceSize = 0x20000;
    Meta->PmuReservedSize = 0x1820000;

    gsp_fmc_boot_params *Params = (gsp_fmc_boot_params *)(Boot + BOOT_META*PAGE + 0x200);
    Params->MetaTarget = 1; // coherent system memory
    Params->MetaSize = sizeof(gsp_wpr_meta);
    Params->MetaAddress = BUS_SRAM + BOOT_META*PAGE;
    Params->IsGspRmBoot = 1;
    Params->ArgsTarget = 1;
    Params->ArgsAddress = BUS_SRAM + RUN_LIBOS*PAGE;
    if(!SRAMWrite(0, Boot, sizeof(Boot))) Fail("SRAM write failed");

    fsp_boot_message Message = {};
    Message.TransportHeader = 0xc0000000;
    Message.MessageHeader = 0x7e | (0x10de << 8) | (0x14 << 24);
    Message.Version = 2;
    Message.Size = sizeof(Message) - 8;
    Message.FirmwareAddress = BUS_SRAM + BOOT_FIRMWARE*PAGE;
    Message.FrtsVidmemOffset = 0x1c00000;
    Message.FrtsVidmemSize = 0x100000;
    Message.BootArgsAddress = BUS_SRAM + BOOT_META*PAGE + 0x200;
    gpu_firmware Hash = ElfSection(FmcFile, "hash"), Key = ElfSection(FmcFile, "publickey"), Sign = ElfSection(FmcFile, "signature");
    memcpy(Message.Hash, Hash.Data, Hash.Size);
    memcpy(Message.PublicKey, Key.Data, Key.Size);
    memcpy(Message.Signature, Sign.Data, Sign.Size);
    RegWrite(REG_FSP_EMEMC, 1 << 24);
    for(u32 Index = 0; Index < sizeof(Message) / 4; ++Index) RegWrite(REG_FSP_EMEMD, ((u32 *)&Message)[Index]);

    PCIeSetLinkSpeed(1); // the schedule is for this speed
    SetRealtime(true);
    b32 Streamed = StreamImage(Image, PaddedBootloader, BootloaderPadded, sizeof(Message));
    SetRealtime(false);
    if(!Streamed) return false;

    // now it verifies the image for ~140ms. that's the time to put the queues where the ring was
    usleep(10000);
    for(u32 Offset = 0; Offset < 0x40; ++Offset) BridgeWrite(XDATA_STATUS_PAGE + Offset, 0);
    SRAMWrite(RUN_COMMAND_HEADER / 4, GPU->Sram + RUN_COMMAND_HEADER*PAGE, (RUN_STATUS - RUN_COMMAND_HEADER)*PAGE);
    RegWrite(REG_FSP_MSGQ_TAIL, RegRead(REG_FSP_MSGQ_HEAD));

    for(u32 Try = 0; Try < 5000; ++Try)
    {
        u32 Error = RegRead(REG_GSP_MAILBOX0);
        u32 Status = RegRead(REG_GSP_HWCFG2);
        if(Error && (Error < 0x100)) return false;
        if(((Error >> 16) != 0xbadf) && ((Status >> 16) != 0xbadf) && !(Status & GSP_HWCFG2_LOCKDOWN))
        {
            // The firmware runs once its status queue appears. Not before that may the link change its speed:
            // the first time takes long, and the GSP hangs if it needs the SRAM then.
            for(Try = 0; Try < 5000; ++Try)
            {
                u32 EntryOffset = 0;
                USBIn(0xE4, XDATA_STATUS_PAGE + offsetof(queue_header, EntryOffset), &EntryOffset, 4);
                if(EntryOffset == PAGE) { PCIeSetLinkSpeed(3); return true; }
                usleep(1000);
            }
            return false;
        }
        usleep(1000);
    }
    return false;
}

//
// Address space and channel
//

#define PTE_VRAM(Address) ((Address) | 0x601)        // valid, the generic memory kind
#define PTE_BUS(Address)  ((Address) | 0x60d)        // the same on the PCIe bus, uncached
#define PDE_VRAM(Address) ((Address) | 0x12)

#define PAGE_TABLE(Level) ((u64)(Level)*PAGE) // at the start of the VRAM

internal void
SetupPageTables(void)
{
    // 57 bit addresses. all we use has the first entry in the upper three levels, the fourth one maps 512MB per entry
    u64 Table[512] = {};
    for(u32 Level = 0; Level < 3; ++Level)
    {
        Table[0] = PDE_VRAM(PAGE_TABLE(Level + 1));
        VramWrite(PAGE_TABLE(Level), Table, PAGE);
    }
    memset(Table, 0, sizeof(Table));
    for(u32 Index = 0; Index < 64; ++Index) Table[(VA_VRAM >> 29) + Index] = PTE_VRAM((u64)Index << 29);
    Table[VA_BUS >> 29] = PTE_BUS(0ull);
    VramWrite(PAGE_TABLE(3), Table, PAGE);
    RegWrite(REG_MMU_INVALIDATE, 0x80000043);
}

struct context_buffer { u32 ID, Size; b32 Physical, Virtual; u64 Address; };

internal void
PromoteContext(u32 Client, u32 Subdevice, u32 Channel, context_buffer *Buffers, u32 Count,
               b32 Physical = true, b32 Virtual = true, u32 ToleratedStatus = 0)
{
    params_promote_context Params = {};
    Params.EngineType = 1;
    Params.ChannelClient = Client;
    Params.ChannelObject = Channel;
    Params.EntryCount = Count;
    for(u32 Index = 0; Index < Count; ++Index)
    {
        context_buffer *Buffer = Buffers + Index;
        promote_entry *Entry = Params.Entries + Index;
        b32 UsePhysical = Physical && Buffer->Physical, UseVirtual = Virtual && Buffer->Virtual;
        Entry->ID = Buffer->ID;
        if(UseVirtual) Entry->Virtual = VA_VRAM + Buffer->Address;
        if(UsePhysical)
        {
            Entry->Physical = Buffer->Address;
            Entry->Size = Buffer->Size;
            Entry->Attributes = 4;
            Entry->Initialize = 1;
            Entry->NonMapped = !UseVirtual;
        }
    }
    RmControl(Client, Subdevice, CTRL_PROMOTE_CONTEXT, &Params, sizeof(Params), ToleratedStatus);
}

internal void
FillChannelMemory(params_channel *Params)
{
    u64 Instance = VramAllocate(PAGE, true);
    Params->Instance = {Instance, PAGE, ADDRESS_SPACE_FB};
    Params->Ramfc = {Instance, 0x200, ADDRESS_SPACE_FB};
    Params->MethodBuffer = {VramAllocate(0x5000, true), 0x5000, ADDRESS_SPACE_FB};
}

internal void
SetupChannel(void)
{
    gpu *GPU = &GlobalGPU;
    GPU->NextHandle = 0xcf000000;
    u64 Root = PAGE_TABLE(0);

    //
    // The firmware's own channel. It saves the "golden" context every other one starts as.
    //
    params_client ClientParams = {};
    RmAlloc(GSP_CLIENT, 0, CLASS_ROOT, &ClientParams, sizeof(ClientParams));
    params_device DeviceParams = {0, GSP_CLIENT};
    u32 Device = RmAlloc(GSP_CLIENT, GSP_CLIENT, CLASS_DEVICE, &DeviceParams, sizeof(DeviceParams));
    params_subdevice SubdeviceParams = {};
    u32 Subdevice = RmAlloc(GSP_CLIENT, Device, CLASS_SUBDEVICE, &SubdeviceParams, sizeof(SubdeviceParams));
    params_vaspace SpaceParams = {};
    u32 Space = RmAlloc(GSP_CLIENT, Device, CLASS_VASPACE, &SpaceParams, sizeof(SpaceParams));

    params_reserved_pdes Reserved = {};
    Reserved.PageSize = Megabytes(512);
    Reserved.AddressLow = VA_RESERVED;
    Reserved.AddressHigh = VA_RESERVED + Megabytes(512) - 1;
    Reserved.LevelCount = 3;
    u8 Shifts[] = {56, 47, 38, 29};
    for(u32 Level = 0; Level < 4; ++Level)
        Reserved.Levels[Level] = {PAGE_TABLE(Level), Level ? (u64)PAGE : 16, 1, Shifts[Level]};
    RmControl(GSP_CLIENT, Space, CTRL_COPY_RESERVED_PDES, &Reserved, sizeof(Reserved));

    u64 Fifo = VramAllocate(PAGE, true);
    params_channel ChannelParams = {};
    ChannelParams.FifoAddress = VA_VRAM + Fifo;
    ChannelParams.FifoEntries = 32;
    ChannelParams.Flags = 0x200320;
    ChannelParams.VASpace = Space;
    ChannelParams.UserdOffset[0] = 32*8;
    ChannelParams.EngineType = 1;
    ChannelParams.ChannelID = 3;
    ChannelParams.InternalFlags = 0x1a;
    ChannelParams.Userd = {Fifo + 32*8, 0x20, ADDRESS_SPACE_FB};
    FillChannelMemory(&ChannelParams);
    u32 Channel = RmAlloc(GSP_CLIENT, Device, CLASS_CHANNEL, &ChannelParams, sizeof(ChannelParams));

    params_context_sizes Sizes = {};
    RmControl(GSP_CLIENT, Subdevice, CTRL_CONTEXT_SIZES, &Sizes, sizeof(Sizes));
    #define ContextSize(Index) ((u32)AlignUp(Sizes.Engine[0].Buffer[Index].Size, Maximum(Sizes.Engine[0].Buffer[Index].Alignment, PAGE)))
    u32 MainSize = (u32)AlignUp(Sizes.Engine[0].Buffer[0].Size + 0x40000, PAGE);
    u32 PatchSize = ContextSize(16);
    context_buffer Buffers[] =
    {
        {0, MainSize, true, true},
        {2, PatchSize, true, true},
        {3, ContextSize(17), false, true},
        {4, ContextSize(18), false, true},
        {5, (u32)AlignUp(ContextSize(19), Megabytes(2)), false, true},
        {6, ContextSize(20), false, true},
        {9, ContextSize(23), true, true},
        {10, ContextSize(24), true, false},
        {11, ContextSize(24), true, true},
    };
    for(u32 Index = 0; Index < ArrayCount(Buffers); ++Index)
        Buffers[Index].Address = VramAllocate(Buffers[Index].Size, false, Megabytes(2));
    PromoteContext(GSP_CLIENT, Subdevice, Channel, Buffers, ArrayCount(Buffers));
    RmAlloc(GSP_CLIENT, Channel, CLASS_COMPUTE);
    RmAlloc(GSP_CLIENT, Channel, CLASS_COPY);

    //
    // Ours
    //
    RmAlloc(USER_CLIENT, 0, CLASS_ROOT, &ClientParams, sizeof(ClientParams));
    DeviceParams.ClientShare = USER_CLIENT;
    Device = RmAlloc(USER_CLIENT, USER_CLIENT, CLASS_DEVICE, &DeviceParams, sizeof(DeviceParams));
    Subdevice = RmAlloc(USER_CLIENT, Device, CLASS_SUBDEVICE, &SubdeviceParams, sizeof(SubdeviceParams));
    GPU->Subdevice = Subdevice;

    params_perf_boost Boost = {0x52, 0xffffffff}; // full speed, for good
    RmControl(USER_CLIENT, Subdevice, CTRL_PERF_BOOST, &Boost, sizeof(Boost));

    SpaceParams.Flags = 0x48; // page faults are reported, the page tables are ours
    SpaceParams.Size = 0x1fffffb000000ull;
    SpaceParams.Base = 0x1000;
    Space = RmAlloc(USER_CLIENT, Device, CLASS_VASPACE, &SpaceParams, sizeof(SpaceParams));
    rpc_set_page_directory Directory = {USER_CLIENT, Device, 0xffffffff, 0, Root, 2, 8, Space, 0, 1, 0xffffffff};
    RpcSend(RPC_SET_PAGE_DIRECTORY, &Directory, sizeof(Directory));
    RpcWait(RPC_SET_PAGE_DIRECTORY);

    params_channel_group GroupParams = {{}, 1};
    u32 Group = RmAlloc(USER_CLIENT, Device, CLASS_CHANNEL_GROUP, &GroupParams, sizeof(GroupParams));
    params_context_share ShareParams = {Space, 1};
    u32 Share = RmAlloc(USER_CLIENT, Group, CLASS_CONTEXT_SHARE, &ShareParams, sizeof(ShareParams));

    GPU->Fifo = VramAllocate(2*PAGE, true);
    u32 UserdOffset = FIFO_ENTRIES*8;
    ChannelParams = {};
    ChannelParams.ObjectError = 1; // there's no such object, but without one there's no error notifier
    ChannelParams.ObjectBuffer = (u32)GPU->Fifo;
    ChannelParams.FifoAddress = VA_VRAM + GPU->Fifo;
    ChannelParams.FifoEntries = FIFO_ENTRIES;
    ChannelParams.ContextShare = Share;
    ChannelParams.UserdHandle[0] = (u32)GPU->Fifo;
    ChannelParams.UserdOffset[0] = UserdOffset;
    ChannelParams.Userd = {GPU->Fifo + UserdOffset, 0x400, ADDRESS_SPACE_FB};
    ChannelParams.ErrorNotifier = {0, 0xecc};
    FillChannelMemory(&ChannelParams);
    Channel = RmAlloc(USER_CLIENT, Group, CLASS_CHANNEL, &ChannelParams, sizeof(ChannelParams));
    RmAlloc(USER_CLIENT, Channel, CLASS_COMPUTE);
    RmAlloc(USER_CLIENT, Channel, CLASS_COPY);

    context_buffer UserBuffers[] = {{0, MainSize, true, true}, {1, PatchSize, true, true}, {2, PatchSize, true, true}};
    for(u32 Index = 0; Index < ArrayCount(UserBuffers); ++Index)
        UserBuffers[Index].Address = VramAllocate(UserBuffers[Index].Size, false, Megabytes(2));
    PromoteContext(USER_CLIENT, Subdevice, Channel, UserBuffers, ArrayCount(UserBuffers), true, false);
    // the firmware answers this one with "object not found" and the next one with "invalid state". both work nevertheless
    PromoteContext(USER_CLIENT, Subdevice, Channel, UserBuffers, ArrayCount(UserBuffers), false, true, 0x57);

    u32 Token = 0xffffffff;
    RmControl(USER_CLIENT, Channel, CTRL_CHANNEL_TOKEN, &Token, sizeof(Token), 0x40);
    if(Token == 0xffffffff) Fail("the channel has no doorbell token");
    GPU->DoorbellToken = Token | (1 << 30);
    u8 Schedule[2] = {1, 0};
    RmControl(USER_CLIENT, Group, CTRL_CHANNEL_SCHEDULE, Schedule, sizeof(Schedule));
}

//
// Commands
//

struct command_buffer { u32 *Base; u32 Count; };

internal void
PushMethod(command_buffer *Commands, u32 Subchannel, u32 Method, u32 Count, ...)
{
    Commands->Base[Commands->Count++] = (2 << 28) | (Count << 16) | (Subchannel << 13) | (Method >> 2);
    va_list Args;
    va_start(Args, Count);
    for(u32 Index = 0; Index < Count; ++Index) Commands->Base[Commands->Count++] = va_arg(Args, u32);
    va_end(Args);
}

#define Low32(Value) ((u32)(u64)(Value))
#define High32(Value) ((u32)((u64)(Value) >> 32))

internal void
PushSemaphore(command_buffer *Commands, u64 Address, u64 Value, u32 Operation)
{
    PushMethod(Commands, 0, METHOD_SEM_ADDR_LO, 5, Low32(Address), High32(Address), Low32(Value), High32(Value), Operation);
}

internal void
SubmitCommands(u64 Address, u32 Count)
{
    gpu *GPU = &GlobalGPU;
    u64 Entry = (VA_VRAM + Address) | ((u64)Count << 42) | (1ull << 41);
    VramWrite(GPU->Fifo + (GPU->FifoPut % FIFO_ENTRIES)*8, &Entry, 8);
    u32 Put = ++GPU->FifoPut % FIFO_ENTRIES;
    VramWrite(GPU->Fifo + FIFO_ENTRIES*8 + 0x8c, &Put, 4);
    RegWrite(REG_DOORBELL, GPU->DoorbellToken);
}

internal void
QmdSet(u8 *Qmd, u32 High, u32 Low, u64 Value)
{
    for(u32 Bit = Low; Bit <= High; ++Bit, Value >>= 1)
    {
        if(Value & 1) Qmd[Bit / 8] |= 1 << (Bit % 8);
        else Qmd[Bit / 8] &= ~(1 << (Bit % 8));
    }
}

#define FRAME_CONSTANTS 0x200
#define FRAME_CONSTANTS_SIZE 0x400
#define FRAME_COMMANDS (FRAME_CONSTANTS + FRAME_CONSTANTS_SIZE)
#define FRAME_SIZE PAGE

internal void
SetupRenderer(gpu_firmware ShaderFile, u32 Width, u32 Height)
{
    gpu *GPU = &GlobalGPU;

    shader_header *Header = (shader_header *)ShaderFile.Data;
    if((ShaderFile.Size < sizeof(*Header)) || (Header->Magic != SHADER_MAGIC) || (ShaderFile.Size < sizeof(*Header) + Header->CodeSize))
        Fail("the shader file is broken");
    GPU->Shader = *Header;
    u32 ProgramPadded = AlignUp(Header->CodeSize, PAGE) + PAGE; // the instruction prefetcher runs past the end
    u8 *Program = (u8 *)calloc(1, ProgramPadded);
    memcpy(Program, Header + 1, Header->CodeSize);
    GPU->Program = VramAllocate(ProgramPadded);
    VramWrite(GPU->Program, Program, ProgramPadded);
    free(Program);

    GPU->PixelsSize = AlignUp(Width*Height*4, 512);
    GPU->Pixels = VramAllocate(GPU->PixelsSize, false, Megabytes(2));
    GPU->Frame = VramAllocate(FRAME_SIZE, true);
    GPU->Go = VramAllocate(PAGE, true);
    GPU->Scratch = VramAllocate(PAGE, true);

    u32 Buffer[64];
    command_buffer Commands = {Buffer};
    PushMethod(&Commands, SUBCHANNEL_COMPUTE, METHOD_SET_OBJECT, 1, CLASS_COMPUTE);
    PushMethod(&Commands, SUBCHANNEL_COPY, METHOD_SET_OBJECT, 1, CLASS_COPY);
    PushMethod(&Commands, SUBCHANNEL_COMPUTE, METHOD_SET_LOCAL_MEMORY_WINDOW, 2, High32(VA_LOCAL_WINDOW), Low32(VA_LOCAL_WINDOW));
    PushMethod(&Commands, SUBCHANNEL_COMPUTE, METHOD_SET_SHARED_MEMORY_WINDOW, 2, High32(VA_SHARED_WINDOW), Low32(VA_SHARED_WINDOW));
    u64 Setup = VramAllocate(PAGE);
    VramWrite(Setup, Buffer, Commands.Count*4);
    SubmitCommands(Setup, Commands.Count);
}

internal void
RenderFrame(scene_uniforms *Scene, u8 *Pixels) // Pixels has room for PixelsSize bytes
{
    gpu *GPU = &GlobalGPU;
    u8 Frame[FRAME_SIZE] = {};
    u64 FrameVA = VA_VRAM + GPU->Frame;
    u64 ProgramVA = VA_VRAM + GPU->Program;
    Scene->Pixels = (u32 *)(VA_VRAM + GPU->Pixels);

    memcpy(Frame + FRAME_CONSTANTS, Scene, sizeof(*Scene)); // the shader finds its arguments at the start of constant buffer 0

    QmdSet(Frame, QMD_MAJOR_VERSION, 5);
    QmdSet(Frame, QMD_QMD_TYPE, 2); // a grid of thread groups
    QmdSet(Frame, QMD_QMD_GROUP_ID, 0x3f);
    QmdSet(Frame, QMD_SASS_VERSION, 0xa4);
    QmdSet(Frame, QMD_API_VISIBLE_CALL_LIMIT, 1);
    QmdSet(Frame, QMD_SAMPLER_INDEX, 1);
    QmdSet(Frame, QMD_INVALIDATE_CACHES, 0xf);
    QmdSet(Frame, QMD_CWD_MEMBAR_TYPE, 1);
    QmdSet(Frame, QMD_PROGRAM_ADDRESS_LOWER, ProgramVA >> 4);
    QmdSet(Frame, QMD_PROGRAM_ADDRESS_UPPER, ProgramVA >> 36);
    QmdSet(Frame, QMD_PROGRAM_PREFETCH_LOWER, ProgramVA >> 8);
    QmdSet(Frame, QMD_PROGRAM_PREFETCH_UPPER, ProgramVA >> 40);
    QmdSet(Frame, QMD_PROGRAM_PREFETCH_SIZE, Minimum(GPU->Shader.CodeSize >> 8, 0x1ff));
    QmdSet(Frame, QMD_REGISTER_COUNT, GPU->Shader.RegisterCount);
    QmdSet(Frame, QMD_BARRIER_COUNT, 1);
    QmdSet(Frame, QMD_MIN_SM_SHARED_MEMORY, 9);
    QmdSet(Frame, QMD_TARGET_SM_SHARED_MEMORY, 9);
    QmdSet(Frame, QMD_MAX_SM_SHARED_MEMORY, 0x1a);
    QmdSet(Frame, QMD_THREADS_X, GPU->Shader.ThreadGroupSize[0]);
    QmdSet(Frame, QMD_THREADS_Y, GPU->Shader.ThreadGroupSize[1]);
    QmdSet(Frame, QMD_THREADS_Z, GPU->Shader.ThreadGroupSize[2]);
    QmdSet(Frame, QMD_GRID_X, AlignUp(Scene->Width, THREAD_GROUP_SIZE) / THREAD_GROUP_SIZE);
    QmdSet(Frame, QMD_GRID_Y, AlignUp(Scene->Height, THREAD_GROUP_SIZE) / THREAD_GROUP_SIZE);
    QmdSet(Frame, QMD_GRID_Z, 1);
    QmdSet(Frame, QMD_CONSTANT_BUFFER0_LOWER, (FrameVA + FRAME_CONSTANTS) >> 6);
    QmdSet(Frame, QMD_CONSTANT_BUFFER0_UPPER, (FrameVA + FRAME_CONSTANTS) >> 38);
    QmdSet(Frame, QMD_CONSTANT_BUFFER0_SIZE, FRAME_CONSTANTS_SIZE >> 4);
    QmdSet(Frame, QMD_CONSTANT_BUFFER0_VALID, 1);
    QmdSet(Frame, QMD_CONSTANT_BUFFER0_INVALIDATE, 1);

    // render, wait until it's done
    command_buffer Commands = {(u32 *)(Frame + FRAME_COMMANDS)};
    PushMethod(&Commands, SUBCHANNEL_COMPUTE, METHOD_INVALIDATE_SHADER_CACHES, 1, 0x1011);
    PushMethod(&Commands, SUBCHANNEL_COMPUTE, METHOD_SEND_PCAS, 1, (u32)(FrameVA >> 8));
    PushMethod(&Commands, SUBCHANNEL_COMPUTE, METHOD_SEND_SIGNALING_PCAS2, 1, 9);
    PushSemaphore(&Commands, VA_VRAM + GPU->Scratch, 0, SEM_RELEASE_WFI_64);

    // then the pixels go through the SRAM: we arm a bulk read, the GPU copies and starts it
    u64 FirstGo = GPU->GoValue + 1;
    for(u32 Offset = 0; Offset < GPU->PixelsSize; Offset += PIXEL_CHUNK_SIZE)
    {
        u32 Size = Minimum(GPU->PixelsSize - Offset, PIXEL_CHUNK_SIZE);
        u64 Source = VA_VRAM + GPU->Pixels + Offset, Dest = VA_BUS + BUS_SRAM, Completion = VA_BUS + BUS_COMPLETION;
        PushSemaphore(&Commands, VA_VRAM + GPU->Go, ++GPU->GoValue, SEM_ACQUIRE_GEQ_64);
        PushMethod(&Commands, SUBCHANNEL_COPY, METHOD_COPY_OFFSET_IN, 4, High32(Source), Low32(Source), High32(Dest), Low32(Dest));
        PushMethod(&Commands, SUBCHANNEL_COPY, METHOD_COPY_LINE_LENGTH, 1, Size);
        PushMethod(&Commands, SUBCHANNEL_COPY, METHOD_COPY_LAUNCH, 1, COPY_LAUNCH_PITCH);
        PushMethod(&Commands, SUBCHANNEL_COPY, METHOD_COPY_SET_SEMAPHORE, 3, High32(Completion), Low32(Completion), 0);
        PushMethod(&Commands, SUBCHANNEL_COPY, METHOD_COPY_LAUNCH, 1, COPY_LAUNCH_RELEASE);
    }
    if(FRAME_COMMANDS + Commands.Count*4 > FRAME_SIZE) Fail("the window is too big");
    VramWrite(GPU->Frame, Frame, FRAME_COMMANDS + Commands.Count*4);
    SubmitCommands(GPU->Frame + FRAME_COMMANDS, Commands.Count);

    u64 Go = FirstGo;
    for(u32 Offset = 0; Offset < GPU->PixelsSize; Offset += PIXEL_CHUNK_SIZE, ++Go)
    {
        u32 Size = Minimum(GPU->PixelsSize - Offset, PIXEL_CHUNK_SIZE);
        SRAMArmRead(Size);
        VramWrite(GPU->Go, &Go, 8);
        if(!USBBulkIn(Pixels + Offset, Size, 5000))
        {
            USBResetPipes();
            params_perf_boost Boost = {0x52, 0xffffffff}; // any message will do, the GSP's complaints come before the answer
            RmControl(USER_CLIENT, GPU->Subdevice, CTRL_PERF_BOOST, &Boost, sizeof(Boost));
            Fail("the GPU didn't finish the frame");
        }
    }
}

internal void
GPUInitialize(gpu_firmware Gsp, gpu_firmware Fmc, gpu_firmware Bootloader, gpu_firmware Shader, u32 Width, u32 Height)
{
    char *Error = USBOpenBridge();
    if(Error) Fail("%s", Error);

    r64 Begin = GetMicroseconds();
    for(u32 Try = 1;; ++Try)
    {
        GlobalGPU.VramUsed = Megabytes(1);
        PCIeSetup();
        SetupQueues();
        if(GspBoot(Gsp, Fmc, Bootloader)) break;
        if(Try == 10) Fail("the GSP firmware doesn't boot");
        printf("zero: the firmware stream was late, trying again\n");
    }
    RpcWait(RPC_EVENT_INIT_DONE);
    printf("zero: GSP firmware is up after %.1fs\n", (GetMicroseconds() - Begin) / 1e6);
    RegWrite(REG_BAR1_BLOCK, 0); // the firmware leaves BAR1 in virtual mode, we want to see the VRAM itself
    RegWrite(REG_VF_BAR1_BLOCK_LOW, 0);
    SetupPageTables();
    SetupChannel();
    SetupRenderer(Shader, Width, Height);
    printf("zero: ready after %.1fs\n", (GetMicroseconds() - Begin) / 1e6);
}

internal void
GPUShutdown(void)
{
    USBOut(0xF3, 0, 0, 0, 0, 10000); // power off
}
