// The platform layer, and the only file that gets compiled: it includes everything else.

#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include "zero_platform.h"
#include "zero_scene.h"
#include "osx_usb.cpp"
#include "zero_gpu.cpp"
#include "zero_scene.cpp"

#define WINDOW_WIDTH 960
#define WINDOW_HEIGHT 540

global_variable volatile b32 GlobalRunning = true;
global_variable NSWindow *GlobalWindow;
global_variable s32 GlobalFrameLimit;      // -frames N: stop after N frames
global_variable char const *GlobalShotName; // -shot file.bmp: write the last frame

internal gpu_firmware
OSXReadFile(char const *Name)
{
    char Path[4096];
    snprintf(Path, sizeof(Path), "%s/../data/%s", [[[NSBundle mainBundle] executablePath].stringByDeletingLastPathComponent UTF8String], Name);
    gpu_firmware Result = {};
    struct stat Stat;
    int File = open(Path, O_RDONLY);
    if((File < 0) || (fstat(File, &Stat) != 0)) Fail("can't read %s (did you run get_firmware.sh?)", Path);
    Result.Size = (u32)Stat.st_size;
    Result.Data = (u8 *)mmap(0, Stat.st_size, PROT_READ, MAP_PRIVATE, File, 0);
    close(File);
    return Result;
}

internal void
OSXWriteBitmap(char const *Name, u8 *Pixels)
{
    u8 Header[54] = {'B', 'M'};
    *(u32 *)(Header + 2) = 54 + WINDOW_WIDTH*WINDOW_HEIGHT*4;
    *(u32 *)(Header + 10) = 54;
    *(u32 *)(Header + 14) = 40;
    *(s32 *)(Header + 18) = WINDOW_WIDTH;
    *(s32 *)(Header + 22) = -WINDOW_HEIGHT;
    *(u32 *)(Header + 26) = 1 | (32 << 16);
    FILE *File = fopen(Name, "wb");
    if(!File) return;
    fwrite(Header, 54, 1, File);
    fwrite(Pixels, WINDOW_WIDTH*WINDOW_HEIGHT*4, 1, File);
    fclose(File);
}

internal void
OSXShowPixels(u8 *Pixels)
{
    CFDataRef Data = CFDataCreate(0, Pixels, WINDOW_WIDTH*WINDOW_HEIGHT*4);
    CGDataProviderRef Provider = CGDataProviderCreateWithCFData(Data);
    CGColorSpaceRef ColorSpace = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGImageRef Image = CGImageCreate(WINDOW_WIDTH, WINDOW_HEIGHT, 8, 32, WINDOW_WIDTH*4, ColorSpace,
                                     (CGBitmapInfo)kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst,
                                     Provider, 0, false, kCGRenderingIntentDefault);
    dispatch_async(dispatch_get_main_queue(), ^{
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        GlobalWindow.contentView.layer.contents = (__bridge id)Image;
        [CATransaction commit];
        CGImageRelease(Image);
    });
    CGColorSpaceRelease(ColorSpace);
    CGDataProviderRelease(Provider);
    CFRelease(Data);
}

internal void *
OSXRenderThread(void *)
{
    // no naps while the firmware is streamed
    id Activity = [[NSProcessInfo processInfo] beginActivityWithOptions:(NSActivityUserInitiated | NSActivityLatencyCritical |
                                                                         NSActivityIdleDisplaySleepDisabled) reason:@"rendering"];
    GPUInitialize(OSXReadFile("gsp-570.190.bin"), OSXReadFile("gb202-fmc-570.190.bin"), OSXReadFile("gb202-bootloader-570.190.bin"),
                  OSXReadFile("scene.shader"), WINDOW_WIDTH, WINDOW_HEIGHT);

    u8 *Pixels = (u8 *)malloc(GlobalGPU.PixelsSize);
    r64 Start = GetMicroseconds(), LastReport = Start;
    for(s32 Frame = 1; GlobalRunning; ++Frame)
    {
        @autoreleasepool
        {
            scene_uniforms Scene;
            UpdateScene(&Scene, (r32)((GetMicroseconds() - Start) / 1e6), WINDOW_WIDTH, WINDOW_HEIGHT);
            RenderFrame(&Scene, Pixels);
            OSXShowPixels(Pixels);

            if((Frame % 60) == 0)
            {
                r64 Now = GetMicroseconds();
                r64 FramesPerSecond = 60.0 / ((Now - LastReport) / 1e6);
                LastReport = Now;
                if(GlobalFrameLimit) printf("zero: frame %d, %.1f fps\n", Frame, FramesPerSecond);
                dispatch_async(dispatch_get_main_queue(), ^{ GlobalWindow.title = [NSString stringWithFormat:@"zero - %.0f fps", FramesPerSecond]; });
            }
            if(GlobalFrameLimit && (Frame >= GlobalFrameLimit)) break;
        }
    }
    if(GlobalShotName) OSXWriteBitmap(GlobalShotName, Pixels);
    GPUShutdown();
    [[NSProcessInfo processInfo] endActivity:Activity];
    exit(0);
}

@interface osx_window_delegate : NSObject<NSWindowDelegate>
@end
@implementation osx_window_delegate
- (BOOL)windowShouldClose:(NSWindow *)Window { GlobalRunning = false; return NO; } // the render thread exits
@end

int
main(int ArgCount, char **Args)
{
    setlinebuf(stdout);
    for(int Index = 1; Index + 1 < ArgCount; Index += 2)
    {
        if(strcmp(Args[Index], "-frames") == 0) GlobalFrameLimit = atoi(Args[Index + 1]);
        if(strcmp(Args[Index], "-shot") == 0) GlobalShotName = Args[Index + 1];
    }

    @autoreleasepool
    {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

        GlobalWindow = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, WINDOW_WIDTH, WINDOW_HEIGHT)
                                                   styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable)
                                                     backing:NSBackingStoreBuffered defer:NO];
        osx_window_delegate *Delegate = [osx_window_delegate new];
        GlobalWindow.delegate = Delegate;
        GlobalWindow.title = @"zero - booting the GPU";
        GlobalWindow.backgroundColor = [NSColor blackColor];
        GlobalWindow.contentView.wantsLayer = YES;
        [GlobalWindow center];
        [GlobalWindow makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
        [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown handler:^NSEvent *(NSEvent *Event) {
            if((Event.keyCode == 53) || [Event.charactersIgnoringModifiers isEqualToString:@"q"]) { GlobalRunning = false; return nil; }
            return Event;
        }];

        pthread_t Thread;
        pthread_create(&Thread, 0, OSXRenderThread, 0);
        [NSApp run];
    }
    return 0;
}
