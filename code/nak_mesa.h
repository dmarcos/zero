#pragma once
// The little we need of Mesa's compiler: NIR, its intermediate language, and NAK, the part for NVIDIA GPUs.
// Mesa has no stable interface. These structures are the ones of version 25.2.7, the library has to match.

#include "zero_platform.h"
#include <stddef.h>

struct nir_list { nir_list *Next, *Previous; };
struct nir_shader;
struct nir_block;

struct nir_control_node { nir_list Node; u32 Type; nir_control_node *Parent; };
struct nir_instr { nir_list Node; nir_block *Block; u8 Type, PassFlags, HasDebugInfo; u32 Index; };
struct nir_def { nir_instr *Parent; nir_list Uses; u32 Index; u8 ComponentCount, BitSize, Divergent, LoopInvariant; };
struct nir_src { u64 Parent; nir_list UseLink; nir_def *Def; };
struct nir_alu_src { nir_src Src; u8 Swizzle[16]; };
struct nir_alu { nir_instr Instr; u32 Op; u32 Flags; nir_def Def; nir_alu_src Src[1]; };
struct nir_load_const { nir_instr Instr; nir_def Def; u64 Value[1]; };
struct nir_intrinsic { nir_instr Instr; u32 Intrinsic; nir_def Def; u8 ComponentCount; s32 Index[8]; char *Name; nir_src Src[1]; };
struct nir_jump { nir_instr Instr; u32 Type; nir_src Condition; nir_block *Target, *ElseTarget; };
struct nir_function_impl
{
    nir_control_node Node;
    void *Function, *Preamble;
    nir_list BodyHead, BodyTail;
    nir_block *EndBlock;
    nir_list LocalsHead, LocalsTail;
    u32 DefCount, BlockCount;
    u8 Structured;
    s32 ValidMetadata;
};
struct nir_builder { u32 CursorType; void *Cursor; u8 Exact; u32 FastMath; nir_shader *Shader; nir_function_impl *Impl; };

struct nir_op_info { char *Name; u8 InputCount; u8 Unused[47]; };
struct nir_intrinsic_info
{
    char *Name;
    u8 SourceCount, SourceComponents[11], HasDest, DestComponents, DestBitSizes, BitSizeSource, IndexCount, Indices[8];
    u8 IndexMap[75]; // where in nir_intrinsic::Index a property is, plus one
    u32 Flags;
};

struct nak_device_info { u8 Unused0[92]; u8 ShaderModel; u8 Unused1[4]; u8 MaxWarpsPerSM; u8 Unused2[30]; };
struct nak_shader_binary
{
    u32 Stage;
    u8 ShaderModel, RegisterCount, BarrierCount, Unused0;
    u32 MaxWarpsPerSM, InstructionCount, CycleCount, Spills[4];
    u32 LocalMemorySize, CallStackSize;
    u16 ThreadGroupSize[3], SharedMemorySize;
    u8 Unused1[676];
    u32 CodeSize;
    void *Code;
    char *Assembly;
};
struct nak_compiler;

static_assert(sizeof(nir_def) == 32, "");
static_assert(offsetof(nir_alu, Src) == 72, "");
static_assert(sizeof(nir_alu_src) == 48, "");
static_assert(offsetof(nir_load_const, Value) == 64, "");
static_assert(offsetof(nir_intrinsic, Index) == 76, "");
static_assert(offsetof(nir_intrinsic, Src) == 120, "");
static_assert(sizeof(nir_jump) == 88, "");
static_assert(offsetof(nir_function_impl, EndBlock) == 80, "");
static_assert(offsetof(nir_function_impl, Structured) == 128, "");
static_assert(sizeof(nir_builder) == 40, "");
static_assert(sizeof(nir_op_info) == 56, "");
static_assert(sizeof(nir_intrinsic_info) == 112, "");
static_assert(sizeof(nak_device_info) == 128, "");
static_assert(offsetof(nak_shader_binary, CodeSize) == 728, "");
static_assert(sizeof(nak_shader_binary) == 752, "");

#define NIR_OP_COUNT 489
#define NIR_INTRINSIC_COUNT 732
#define NIR_STAGE_COMPUTE 5
#define NIR_JUMP_GOTO 4
#define NIR_JUMP_GOTO_IF 5
#define NIR_CURSOR_AFTER_BLOCK 1
#define NIR_SHADER_THREAD_GROUP_SIZE 328 // offset of the u16[3] in nir_shader

#define NIR_INDEX_WRITE_MASK 1
#define NIR_INDEX_ACCESS 17
#define NIR_INDEX_ALIGN_MUL 20
#define NIR_INDEX_COMPONENT_COUNT 55
#define NIR_INDEX_BIT_SIZE 57

extern "C"
{
    extern nir_op_info const nir_op_infos[];
    extern nir_intrinsic_info const nir_intrinsic_infos[];

    void glsl_type_singleton_init_or_ref(void);
    nir_builder nir_builder_init_simple_shader(u32 Stage, void const *Options, char const *Name, ...);
    nir_block *nir_block_create(nir_shader *Shader);
    nir_load_const *nir_load_const_instr_create(nir_shader *Shader, u32 ComponentCount, u32 BitSize);
    nir_intrinsic *nir_intrinsic_instr_create(nir_shader *Shader, u32 Intrinsic);
    nir_alu *nir_alu_instr_create(nir_shader *Shader, u32 Op);
    nir_jump *nir_jump_instr_create(nir_shader *Shader, u32 Type);
    void nir_def_init(nir_instr *Instr, nir_def *Def, u32 ComponentCount, u32 BitSize);
    void nir_builder_instr_insert(nir_builder *Builder, nir_instr *Instr);
    nir_def *nir_build_alu(nir_builder *Builder, u32 Op, nir_def *A, nir_def *B, nir_def *C, nir_def *D);
    bool nir_lower_goto_ifs(nir_shader *Shader);
    bool nir_lower_reg_intrinsics_to_ssa(nir_shader *Shader);
    void nir_print_shader(nir_shader *Shader, void *File);

    nak_compiler *nak_compiler_create(nak_device_info *Info);
    void const *nak_nir_options(nak_compiler *Compiler);
    void nak_preprocess_nir(nir_shader *Shader, nak_compiler *Compiler);
    nak_shader_binary *nak_compile_shader(nir_shader *Shader, bool DumpAssembly, nak_compiler *Compiler, u32 RobustModes, void *FragmentKey);
}
