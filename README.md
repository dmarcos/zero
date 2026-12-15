# zero

A 3D scene on an RTX 5090, on a Mac, over USB, from scratch.

No three.js, no WebGL, no Browser, no engine, no libraries, no Rust, no OpenGL, no Metal, no CUDA runtime, no driver: the program contains the GPU's driver. It needs no kernel extension either, all of it is one normal process.

## What you need

- A Mac with Apple silicon and Xcode's command line tools (`xcode-select --install`)
- A GB202 GPU (RTX 5090). The driver refuses other chips
- tiny corp's USB adapter, an ASM2464PD with their firmware (USB ID `3801:0001`), and power for the card

## Build and run

    ./get_firmware.sh     # 64MB of NVIDIA's signed firmware, once
    ./build.sh
    ./build/zero          # Esc or Q quits

There is nothing to install. The window opens right away, the first frame comes after about 5 seconds.

`data/scene.shader` is the compiled GPU code. To change `code/zero_scene_gpu.cpp` you also need LLVM and NAK, Mesa's
compiler for NVIDIA GPUs:

    brew install llvm     # version 19 is tested
    ./get_compiler.sh     # 7MB, once
    ./build.sh gpu

clang (LLVM) compiles and optimizes the C++, `code/nak_compiler.cpp` translates LLVM's instructions to Mesa's NIR, and NAK
makes machine code out of that. NVIDIA's tools aren't involved. `get_compiler.sh` downloads a prebuilt library, the package
[tinymesa](https://pypi.org/project/tinymesa/) from PyPI. Its checksum is verified, but it's someone else's build.

The translator knows the instructions this shader needs and some more, and stops with an error at anything else. There are
no vectors, textures, shared memory or stack.

## The code

`build.sh` compiles one file, `osx_zero.mm`, which includes the others.

| File | |
|---|---|
| `code/osx_zero.mm` | window, render loop, files |
| `code/osx_usb.cpp` | IOKit USB, the bridge's SRAM, PCIe requests through the bridge |
| `code/zero_gpu.cpp` | the driver: boot, messages, page tables, channel, launching the shader, reading pixels |
| `code/zero_gpu.h` | registers, methods and structures |
| `code/zero_scene.cpp` | animation, on the CPU |
| `code/zero_scene_gpu.cpp` | the renderer, on the GPU: one thread per pixel sphere traces a distance field |
| `code/nak_compiler.cpp` | a separate program, the GPU compiler: LLVM IR to GB202 machine code |
| `code/nak_mesa.h` | the part of Mesa's interface it uses |

## How it works

1. **USB to PCIe.** The bridge turns USB control requests into PCIe reads and writes. That gives us the card's registers
   and its VRAM. The other way around, all the GPU can reach is the bridge's 512KB of SRAM.
2. **Boot.** The card only works with NVIDIA's GSP firmware running on it. Its boot ROM wants to read a 61MB image from
   system memory, which we don't have. But it reads at a constant rate, so its page tables point at the same 64 pages of
   SRAM again and again, and we refill them on a schedule. If macOS is late the signature doesn't match, and we start over.
3. **Messages.** Two ring buffers in the SRAM. We ask the firmware for a context and a channel.
4. **Memory.** Four pages of page tables map all of the VRAM linearly.
5. **A frame.** One command buffer: launch the compute shader, wait, then copy the image in 256KB pieces to the SRAM.
   Each copy ends with a write to the bridge that starts the USB transfer of that piece.

## When something goes wrong

- Every start power cycles the card, so it doesn't matter how the last run ended.
- "in use by another program": quit it, tinygrad for example.
- Add `-DZERO_TRACE=1` in `build.sh` to see the messages to and from the GSP.
- `./build/zero -frames 300 -shot frame.bmp` renders 300 frames, prints the frame rate and saves the last one.

## Credits

The driver is derived from [tinygrad](https://github.com/tinygrad/tinygrad)'s user space NVIDIA driver (MIT, the tiny corp).
Structures and register names come from NVIDIA's
[open-gpu-kernel-modules](https://github.com/NVIDIA/open-gpu-kernel-modules) (MIT). NAK and NIR are part of [Mesa](https://mesa3d.org) (MIT). The firmware is NVIDIA's, under its own
license, and isn't part of this repository.
