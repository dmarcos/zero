// Talks to the ASM2464PD USB4/PCIe bridge through IOKit. The bridge runs tinygrad's firmware, which offers:
//   0xF0  PCIe requests: single dwords (mode 0), or a stream of them fed by the bulk OUT pipe (mode 1)
//   0xF2  arm a DMA between a bulk pipe and the bridge's 512KB of SRAM. The GPU sees that SRAM at bus address 0x200000
//   0xF3  power of the PCIe slot
//   0xE4  read the bridge's registers,  0xE5 write one of them

#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>

#define BRIDGE_VENDOR 0x3801
#define BRIDGE_PRODUCT 0x0001

struct usb_bridge
{
    IOUSBDeviceInterface500 **Device;
    IOUSBInterfaceInterface500 **Interface;
    u8 PipeOut, PipeIn;
};
global_variable usb_bridge GlobalBridge;

internal void *
USBQueryInterface(io_service_t Service, CFUUIDRef ClientType, CFUUIDRef InterfaceID)
{
    void *Result = 0;
    IOCFPlugInInterface **Plugin = 0;
    SInt32 Score;
    if((IOCreatePlugInInterfaceForService(Service, ClientType, kIOCFPlugInInterfaceID, &Plugin, &Score) == kIOReturnSuccess) && Plugin)
    {
        (*Plugin)->QueryInterface(Plugin, CFUUIDGetUUIDBytes(InterfaceID), (LPVOID *)&Result);
        (*Plugin)->Release(Plugin);
    }
    return Result;
}

internal b32
USBControl(u8 Type, u8 Request, u16 Value, u16 Index, void *Data, u16 Size, u32 Timeout = 1000)
{
    IOUSBDevRequestTO Req = {};
    Req.bmRequestType = Type;
    Req.bRequest = Request;
    Req.wValue = Value;
    Req.wIndex = Index;
    Req.wLength = Size;
    Req.pData = Data;
    Req.noDataTimeout = Timeout;
    Req.completionTimeout = Timeout;
    IOReturn Error = (*GlobalBridge.Device)->DeviceRequestTO(GlobalBridge.Device, &Req);
    return (Error == kIOReturnSuccess) && (Req.wLenDone == Size);
}
internal b32 USBOut(u8 Request, u16 Value, u16 Index = 0, void *Data = 0, u16 Size = 0, u32 Timeout = 1000)
{ return USBControl(0x40, Request, Value, Index, Data, Size, Timeout); }
internal b32 USBIn(u8 Request, u16 Value, void *Data, u16 Size)
{ return USBControl(0xC0, Request, Value, 0, Data, Size); }

internal b32
USBBulkOut(void *Data, u32 Size)
{
    return (*GlobalBridge.Interface)->WritePipeTO(GlobalBridge.Interface, GlobalBridge.PipeOut, Data, Size, 5000, 5000) == kIOReturnSuccess;
}

internal b32
USBBulkIn(void *Data, u32 Size, u32 Timeout)
{
    UInt32 Got = Size;
    IOReturn Error = (*GlobalBridge.Interface)->ReadPipeTO(GlobalBridge.Interface, GlobalBridge.PipeIn, Data, &Got, Timeout, Timeout);
    return (Error == kIOReturnSuccess) && (Got == Size);
}

internal void
USBResetPipes(void)
{
    (*GlobalBridge.Interface)->ClearPipeStallBothEnds(GlobalBridge.Interface, GlobalBridge.PipeIn);
    (*GlobalBridge.Interface)->ClearPipeStallBothEnds(GlobalBridge.Interface, GlobalBridge.PipeOut);
    (*GlobalBridge.Interface)->SetAlternateInterface(GlobalBridge.Interface, 0);
}

internal char *
USBOpenBridge(void) // returns what went wrong, or 0
{
    CFMutableDictionaryRef Match = IOServiceMatching("IOUSBHostDevice");
    s32 Vendor = BRIDGE_VENDOR, Product = BRIDGE_PRODUCT;
    CFDictionarySetValue(Match, CFSTR("idVendor"), CFNumberCreate(0, kCFNumberSInt32Type, &Vendor));
    CFDictionarySetValue(Match, CFSTR("idProduct"), CFNumberCreate(0, kCFNumberSInt32Type, &Product));
    io_service_t Service = IOServiceGetMatchingService(0, Match);
    if(!Service) return (char *)"the USB GPU adapter isn't connected";

    IOUSBDeviceInterface500 **Device = (IOUSBDeviceInterface500 **)
        USBQueryInterface(Service, kIOUSBDeviceUserClientTypeID, kIOUSBDeviceInterfaceID500);
    IOObjectRelease(Service);
    if(!Device) return (char *)"can't talk to the USB GPU adapter";
    if((*Device)->USBDeviceOpen(Device) != kIOReturnSuccess) return (char *)"the USB GPU adapter is in use by another program";
    GlobalBridge.Device = Device;

    UInt8 Configuration = 0;
    (*Device)->GetConfiguration(Device, &Configuration);
    if(Configuration != 1) (*Device)->SetConfiguration(Device, 1);

    IOUSBFindInterfaceRequest Find = {kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare,
                                      kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare};
    io_iterator_t Iterator = 0;
    (*Device)->CreateInterfaceIterator(Device, &Find, &Iterator);
    io_service_t InterfaceService = IOIteratorNext(Iterator);
    if(!InterfaceService) return (char *)"the USB GPU adapter has no interface";
    IOUSBInterfaceInterface500 **Interface = (IOUSBInterfaceInterface500 **)
        USBQueryInterface(InterfaceService, kIOUSBInterfaceUserClientTypeID, kIOUSBInterfaceInterfaceID500);
    IOObjectRelease(InterfaceService);
    IOObjectRelease(Iterator);
    if(!Interface || ((*Interface)->USBInterfaceOpen(Interface) != kIOReturnSuccess)) return (char *)"can't open the adapter's interface";
    GlobalBridge.Interface = Interface;
    (*Interface)->SetAlternateInterface(Interface, 0);

    UInt8 PipeCount = 0;
    (*Interface)->GetNumEndpoints(Interface, &PipeCount);
    for(u8 Pipe = 1; Pipe <= PipeCount; ++Pipe)
    {
        UInt8 Direction, Number, Type, Interval;
        UInt16 PacketSize;
        (*Interface)->GetPipeProperties(Interface, Pipe, &Direction, &Number, &Type, &PacketSize, &Interval);
        if((Direction == kUSBOut) && (Number == 2)) GlobalBridge.PipeOut = Pipe;
        if((Direction == kUSBIn) && (Number == 1)) GlobalBridge.PipeIn = Pipe;
    }
    return (GlobalBridge.PipeOut && GlobalBridge.PipeIn) ? 0 : (char *)"the adapter's bulk pipes are missing";
}

//
// The bridge
//

internal u8 BridgeRead(u16 Address) { u8 Result = 0; USBIn(0xE4, Address, &Result, 1); return Result; }
internal void BridgeWrite(u16 Address, u8 Value) { USBOut(0xE5, Address, Value); }
internal void BridgeSet(u16 Address, u8 Bits) { BridgeWrite(Address, BridgeRead(Address) | Bits); }
internal void BridgeClear(u16 Address, u8 Bits) { BridgeWrite(Address, BridgeRead(Address) & ~Bits); }

#define SRAM_SLOT Kilobytes(16)

internal b32
SRAMWrite(u32 Slot, void *Data, u32 Size) // Size is a multiple of 512
{
    u32 Slots = (Size + SRAM_SLOT - 1) / SRAM_SLOT;
    return USBOut(0xF2, Size / 512, Slot | (Slots << 8)) && USBBulkOut(Data, Size);
}

internal b32
SRAMArmRead(u32 Size) // always from slot 0. the data comes once the GPU writes to the bridge's completion queue
{
    u32 Slots = (Size + SRAM_SLOT - 1) / SRAM_SLOT;
    return USBOut(0xF2, (Size / 512) | 0x8000, Slots << 8);
}

internal b32
PCIeRequest(u8 Type, u64 Address, u32 *Value, u32 Size)
{
    b32 IsWrite = (Type & 0x40) != 0;
    b32 IsPosted = (Type == 0x60);
    u32 Shift = (Address & 3)*8;
    u8 ByteEnables = ((1 << Size) - 1) << (Address & 3);
    for(u32 Try = 0; Try < 10; ++Try)
    {
        u32 Packet[3] = {(u32)Address & ~3u, (u32)(Address >> 32), IsWrite ? (*Value << Shift) : 0};
        if(!USBOut(0xF0, Type | (ByteEnables << 8), 0, Packet, sizeof(Packet))) return false;
        if(IsPosted) return true;

        u8 Reply[8];
        if(!USBIn(0xF0, 0, Reply, 8)) return false;
        if(Reply[7] == 0)
        {
            if(Reply[4] >> 5) return false;
            if(!IsWrite) *Value = (*(u32 *)Reply >> Shift) & (u32)((1ull << (Size*8)) - 1);
            return true;
        }
        usleep(1000);
    }
    return false;
}

internal u32
PCIeConfigRead(u32 Bus, u32 Offset, u32 Size = 4)
{
    u32 Result = 0xffffffff;
    PCIeRequest(Bus ? 0x05 : 0x04, (Bus << 24) | Offset, &Result, Size);
    return Result;
}

internal void
PCIeConfigWrite(u32 Bus, u32 Offset, u32 Value, u32 Size = 4)
{
    PCIeRequest(Bus ? 0x45 : 0x44, (Bus << 24) | Offset, &Value, Size);
}

internal b32
PCIeMemoryWrite(u64 Address, void *Data, u32 Size) // whole dwords, ~4MB/s
{
    u32 Packet[3] = {(u32)Address, (u32)(Address >> 32), Size / 4};
    return USBOut(0xF0, 0x60 | (0xF << 8), 1, Packet, sizeof(Packet)) && USBBulkOut(Data, Size);
}

internal void
BridgePowerCycleSlot(void)
{
    // a program that was killed in the middle of a transfer leaves the bridge's DMA engine armed: reset it first
    USBResetPipes();
    BridgeSet(0xC42A, 0x01); BridgeSet(0x900B, 0x01); BridgeSet(0xC42A, 0x08);
    BridgeClear(0xC42A, 0x01); BridgeClear(0x900B, 0x01); BridgeClear(0xC42A, 0x08);
    BridgeSet(0xB298, 0x04); BridgeClear(0xB298, 0x04);
    BridgeWrite(0x9094, 0x01); BridgeWrite(0x9094, 0x08);

    USBOut(0xF3, 0, 0, 0, 0, 10000);
    sleep(1);
    USBOut(0xF3, 1, 0, 0, 0, 10000);
    sleep(1);
}
