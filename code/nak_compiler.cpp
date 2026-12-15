// The shader compiler: LLVM IR in, GB202 machine code out.
//
//     nak_compiler scene.bc scene.shader
//
// clang has already optimized the code. Every LLVM instruction becomes one or two of NIR, block by block, and NAK does
// the rest: instruction selection, register allocation, scheduling. Only what a shader like ours needs is supported,
// everything else is an error.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <llvm-c/Core.h>
#include <llvm-c/IRReader.h>
#include <llvm-c/Target.h>

#include "zero_scene.h"
#include "zero_shader.h"
#include "nak_mesa.h"

struct value_entry
{
    void *Key;          // an LLVM value or block
    nir_def *Def;       // pointers into the arguments are 32 bit offsets in the constant buffer
    b32 IsArgumentPointer;
    nir_def *Register;  // of a phi
    nir_block *Block;
};

#define VALUE_TABLE_SIZE 65536
global_variable value_entry GlobalValues[VALUE_TABLE_SIZE];
global_variable nir_builder GlobalBuilder;
global_variable LLVMTargetDataRef GlobalLayout;

internal void
Fail(char const *Format, ...)
{
    va_list Args;
    va_start(Args, Format);
    fprintf(stderr, "nak_compiler: ");
    vfprintf(stderr, Format, Args);
    fprintf(stderr, "\n");
    va_end(Args);
    exit(1);
}

internal void
FailAt(char const *Message, LLVMValueRef Value)
{
    Fail("%s: %s", Message, LLVMPrintValueToString(Value));
}

internal value_entry *
GetEntry(void *Key)
{
    u32 Index = (u32)(((u64)Key >> 4)*0x9e3779b97f4a7c15ull >> 48);
    for(u32 Probe = 0; Probe < VALUE_TABLE_SIZE; ++Probe, Index = (Index + 1) % VALUE_TABLE_SIZE)
    {
        value_entry *Entry = GlobalValues + Index;
        if(!Entry->Key) Entry->Key = Key;
        if(Entry->Key == Key) return Entry;
    }
    Fail("the shader is too big");
    return 0;
}

//
// NIR
//

internal nir_def *
Alu(char const *Name, nir_def *A, nir_def *B = 0, nir_def *C = 0)
{
    for(u32 Op = 0; Op < NIR_OP_COUNT; ++Op)
    {
        if(strcmp(nir_op_infos[Op].Name, Name) == 0) return nir_build_alu(&GlobalBuilder, Op, A, B, C, 0);
    }
    Fail("this version of Mesa has no operation %s", Name);
    return 0;
}

internal nir_def *
Constant(u64 Value, u32 BitSize)
{
    nir_load_const *Load = nir_load_const_instr_create(GlobalBuilder.Shader, 1, BitSize);
    Load->Value[0] = (BitSize == 64) ? Value : (Value & ((1ull << BitSize) - 1));
    nir_builder_instr_insert(&GlobalBuilder, &Load->Instr);
    return &Load->Def;
}

internal nir_intrinsic *
Intrinsic(char const *Name)
{
    for(u32 Index = 0; Index < NIR_INTRINSIC_COUNT; ++Index)
    {
        if(strcmp(nir_intrinsic_infos[Index].Name, Name) == 0) return nir_intrinsic_instr_create(GlobalBuilder.Shader, Index);
    }
    Fail("this version of Mesa has no intrinsic %s", Name);
    return 0;
}

internal void
SetIndex(nir_intrinsic *Instr, u32 Property, s32 Value)
{
    u32 Where = nir_intrinsic_infos[Instr->Intrinsic].IndexMap[Property];
    if(!Where) Fail("%s: wrong version of Mesa", nir_intrinsic_infos[Instr->Intrinsic].Name);
    Instr->Index[Where - 1] = Value;
}

internal nir_def *
Insert(nir_intrinsic *Instr, u32 ComponentCount = 0, u32 BitSize = 0)
{
    if(ComponentCount) nir_def_init(&Instr->Instr, &Instr->Def, ComponentCount, BitSize);
    nir_builder_instr_insert(&GlobalBuilder, &Instr->Instr);
    return &Instr->Def;
}

internal nir_def *
LoadArgument(nir_def *Offset, u32 BitSize)
{
    nir_intrinsic *Load = Intrinsic("ldc_nv");
    Load->ComponentCount = 1;
    Load->Src[0].Def = Constant(0, 32); // constant buffer 0
    Load->Src[1].Def = Offset;
    SetIndex(Load, NIR_INDEX_ALIGN_MUL, BitSize / 8);
    return Insert(Load, 1, BitSize);
}

internal nir_def *
ReadThreadID(char const *Name, u32 Component)
{
    nir_def *Vector = Insert(Intrinsic(Name), 3, 32);
    u32 Op = 0;
    while(strcmp(nir_op_infos[Op].Name, "mov") != 0) ++Op;
    nir_alu *Move = nir_alu_instr_create(GlobalBuilder.Shader, Op);
    Move->Src[0].Src.Def = Vector;
    Move->Src[0].Swizzle[0] = (u8)Component;
    nir_def_init(&Move->Instr, &Move->Def, 1, 32);
    nir_builder_instr_insert(&GlobalBuilder, &Move->Instr);
    return &Move->Def;
}

internal void
Jump(nir_block *Target, nir_def *Condition = 0, nir_block *ElseTarget = 0)
{
    nir_jump *Instr = nir_jump_instr_create(GlobalBuilder.Shader, Condition ? NIR_JUMP_GOTO_IF : NIR_JUMP_GOTO);
    Instr->Target = Target;
    Instr->ElseTarget = ElseTarget;
    Instr->Condition.Def = Condition;
    nir_builder_instr_insert(&GlobalBuilder, &Instr->Instr);
}

//
// LLVM to NIR
//

internal u32
GetBitSize(LLVMTypeRef Type)
{
    switch(LLVMGetTypeKind(Type))
    {
        case LLVMFloatTypeKind: return 32;
        case LLVMDoubleTypeKind: return 64;
        case LLVMPointerTypeKind: return 64;
        case LLVMIntegerTypeKind:
        {
            u32 Width = LLVMGetIntTypeWidth(Type);
            if((Width == 1) || (Width == 8) || (Width == 16) || (Width == 32) || (Width == 64)) return Width;
        }
        default: Fail("a type isn't supported: %s", LLVMPrintTypeToString(Type)); return 0;
    }
}

internal nir_def *
GetValue(LLVMValueRef Value)
{
    if(LLVMIsConstant(Value))
    {
        u32 BitSize = GetBitSize(LLVMTypeOf(Value));
        if(LLVMIsNull(Value) || LLVMIsUndef(Value) || LLVMIsPoison(Value)) return Constant(0, BitSize);
        if(LLVMIsAConstantInt(Value)) return Constant(LLVMConstIntGetZExtValue(Value), BitSize);
        if(LLVMIsAConstantFP(Value))
        {
            LLVMBool Lossy;
            union { r64 R64; r32 R32; u64 U64; } Bits = {LLVMConstRealGetDouble(Value, &Lossy)};
            if(BitSize == 32) { r32 Single = (r32)Bits.R64; Bits.U64 = 0; Bits.R32 = Single; }
            return Constant(Bits.U64, BitSize);
        }
        FailAt("a constant isn't supported", Value);
    }
    nir_def *Result = GetEntry(Value)->Def;
    if(!Result) FailAt("used before it's computed", Value);
    return Result;
}

internal nir_def *
Compare(LLVMValueRef Value, nir_def *A, nir_def *B)
{
    if(LLVMGetInstructionOpcode(Value) == LLVMICmp)
    {
        switch(LLVMGetICmpPredicate(Value))
        {
            case LLVMIntEQ:  return Alu("ieq", A, B);
            case LLVMIntNE:  return Alu("ine", A, B);
            case LLVMIntUGT: return Alu("ult", B, A);
            case LLVMIntUGE: return Alu("uge", A, B);
            case LLVMIntULT: return Alu("ult", A, B);
            case LLVMIntULE: return Alu("uge", B, A);
            case LLVMIntSGT: return Alu("ilt", B, A);
            case LLVMIntSGE: return Alu("ige", A, B);
            case LLVMIntSLT: return Alu("ilt", A, B);
            case LLVMIntSLE: return Alu("ige", B, A);
        }
    }
    switch(LLVMGetFCmpPredicate(Value))
    {
        // ordered: false if there's a NaN
        case LLVMRealOEQ: return Alu("feq", A, B);
        case LLVMRealOGT: return Alu("flt", B, A);
        case LLVMRealOGE: return Alu("fge", A, B);
        case LLVMRealOLT: return Alu("flt", A, B);
        case LLVMRealOLE: return Alu("fge", B, A);
        case LLVMRealORD: return Alu("iand", Alu("feq", A, A), Alu("feq", B, B));
        // unordered: true if there's one
        case LLVMRealUNE: return Alu("fneu", A, B);
        case LLVMRealUGT: return Alu("inot", Alu("fge", B, A));
        case LLVMRealUGE: return Alu("inot", Alu("flt", A, B));
        case LLVMRealULT: return Alu("inot", Alu("fge", A, B));
        case LLVMRealULE: return Alu("inot", Alu("flt", B, A));
        case LLVMRealUNO: return Alu("ior", Alu("fneu", A, A), Alu("fneu", B, B));
        default: FailAt("a comparison isn't supported", Value); return 0;
    }
}

internal nir_def *
Call(LLVMValueRef Value)
{
    size_t Length;
    char const *Name = LLVMGetValueName2(LLVMGetCalledValue(Value), &Length);

    // no code
    if(strncmp(Name, "llvm.lifetime.", 14) == 0) return 0;
    if(strncmp(Name, "llvm.assume", 11) == 0) return 0;
    if(strncmp(Name, "llvm.experimental.noalias", 25) == 0) return 0;

    char const *ThreadIDs[][2] = {{"llvm.nvvm.read.ptx.sreg.tid.", "load_local_invocation_id"},
                                  {"llvm.nvvm.read.ptx.sreg.ctaid.", "load_workgroup_id"}};
    for(u32 Index = 0; Index < ArrayCount(ThreadIDs); ++Index)
    {
        size_t Prefix = strlen(ThreadIDs[Index][0]);
        if(strncmp(Name, ThreadIDs[Index][0], Prefix) == 0) return ReadThreadID(ThreadIDs[Index][1], Name[Prefix] - 'x');
    }

    char const *Functions[][2] =
    {
        {"llvm.maxnum.f32", "fmax"}, {"llvm.minnum.f32", "fmin"},
        {"llvm.nvvm.fmax.f", "fmax"}, {"llvm.nvvm.fmin.f", "fmin"},
        {"llvm.fabs.f32", "fabs"}, {"llvm.nvvm.fabs.f", "fabs"},
        {"llvm.sqrt.f32", "fsqrt"}, {"llvm.nvvm.sqrt.rn.f", "fsqrt"}, {"llvm.nvvm.sqrt.approx.f", "fsqrt"},
        {"llvm.floor.f32", "ffloor"}, {"llvm.ceil.f32", "fceil"}, {"llvm.trunc.f32", "ftrunc"}, {"llvm.rint.f32", "fround_even"},
        {"llvm.nvvm.ex2.approx.f", "fexp2"}, {"llvm.nvvm.lg2.approx.f", "flog2"},
        {"llvm.fma.f32", "ffma"}, {"llvm.fmuladd.f32", "ffma"},
        {"llvm.smax.i32", "imax"}, {"llvm.smin.i32", "imin"}, {"llvm.umax.i32", "umax"}, {"llvm.umin.i32", "umin"}, {"llvm.abs.i32", "iabs"},
    };
    for(u32 Index = 0; Index < ArrayCount(Functions); ++Index)
    {
        if(strcmp(Name, Functions[Index][0]) == 0)
        {
            nir_def *Args[3] = {};
            for(u32 Arg = 0; Arg < LLVMGetNumArgOperands(Value) && Arg < 3; ++Arg)
            {
                if((Arg == 1) && (strcmp(Name, "llvm.abs.i32") == 0)) break; // a flag
                Args[Arg] = GetValue(LLVMGetOperand(Value, Arg));
            }
            return Alu(Functions[Index][1], Args[0], Args[1], Args[2]);
        }
    }
    FailAt("a function isn't supported", Value);
    return 0;
}

internal nir_def *
PointerOffset(LLVMValueRef Value, b32 IsArgumentPointer)
{
    nir_def *Result = GetValue(LLVMGetOperand(Value, 0));
    LLVMTypeRef Type = LLVMGetGEPSourceElementType(Value);
    u64 ConstantOffset = 0;
    for(s32 Index = 1; Index < LLVMGetNumOperands(Value); ++Index)
    {
        LLVMValueRef Operand = LLVMGetOperand(Value, Index);
        if(Index > 1)
        {
            if(LLVMGetTypeKind(Type) == LLVMStructTypeKind)
            {
                u32 Member = (u32)LLVMConstIntGetZExtValue(Operand);
                ConstantOffset += LLVMOffsetOfElement(GlobalLayout, Type, Member);
                Type = LLVMStructGetTypeAtIndex(Type, Member);
                continue;
            }
            Type = LLVMGetElementType(Type);
        }
        u64 Size = LLVMABISizeOfType(GlobalLayout, Type);
        if(LLVMIsAConstantInt(Operand)) ConstantOffset += LLVMConstIntGetSExtValue(Operand)*Size;
        else
        {
            nir_def *Scaled = GetValue(Operand);
            u32 BitSize = IsArgumentPointer ? 32 : 64;
            if(Scaled->BitSize != BitSize) Scaled = Alu((BitSize == 64) ? "i2i64" : "i2i32", Scaled);
            Result = Alu("iadd", Result, Alu("imul", Scaled, Constant(Size, BitSize)));
        }
    }
    if(ConstantOffset) Result = Alu("iadd", Result, Constant(ConstantOffset, Result->BitSize));
    return Result;
}

internal nir_def *
Convert(char const *Kind, LLVMValueRef Value)
{
    char Name[16];
    snprintf(Name, sizeof(Name), "%s%u", Kind, GetBitSize(LLVMTypeOf(Value)));
    return Alu(Name, GetValue(LLVMGetOperand(Value, 0)));
}

internal void
StorePhis(LLVMBasicBlockRef From, LLVMBasicBlockRef To)
{
    for(LLVMValueRef Phi = LLVMGetFirstInstruction(To); Phi && LLVMIsAPHINode(Phi); Phi = LLVMGetNextInstruction(Phi))
    {
        for(u32 Index = 0; Index < LLVMCountIncoming(Phi); ++Index)
        {
            if(LLVMGetIncomingBlock(Phi, Index) != From) continue;
            LLVMValueRef Incoming = LLVMGetIncomingValue(Phi, Index);
            if(!LLVMIsConstant(Incoming) && GetEntry(Incoming)->IsArgumentPointer) FailAt("a pointer to the arguments can't change", Phi);
            nir_intrinsic *Store = Intrinsic("store_reg");
            Store->ComponentCount = 1;
            Store->Src[0].Def = GetValue(Incoming);
            Store->Src[1].Def = GetEntry(Phi)->Register;
            SetIndex(Store, NIR_INDEX_WRITE_MASK, 1);
            Insert(Store);
            break;
        }
    }
}

internal void
Translate(LLVMValueRef Value)
{
    value_entry *Entry = GetEntry(Value);
    LLVMOpcode Opcode = LLVMGetInstructionOpcode(Value);

    struct { LLVMOpcode Opcode; char const *Name; } Operations[] =
    {
        {LLVMFAdd, "fadd"}, {LLVMFSub, "fsub"}, {LLVMFMul, "fmul"}, {LLVMFDiv, "fdiv"},
        {LLVMAdd, "iadd"}, {LLVMSub, "isub"}, {LLVMMul, "imul"},
        {LLVMSDiv, "idiv"}, {LLVMUDiv, "udiv"}, {LLVMSRem, "irem"}, {LLVMURem, "umod"},
        {LLVMAnd, "iand"}, {LLVMOr, "ior"}, {LLVMXor, "ixor"},
    };
    for(u32 Index = 0; Index < ArrayCount(Operations); ++Index)
    {
        if(Opcode == Operations[Index].Opcode)
        {
            Entry->Def = Alu(Operations[Index].Name, GetValue(LLVMGetOperand(Value, 0)), GetValue(LLVMGetOperand(Value, 1)));
            return;
        }
    }

    b32 FromBool = LLVMGetNumOperands(Value) && (LLVMTypeOf(LLVMGetOperand(Value, 0)) == LLVMInt1Type());
    switch(Opcode)
    {
        case LLVMPHI:
        {
            nir_intrinsic *Load = Intrinsic("load_reg");
            Load->ComponentCount = 1;
            Load->Src[0].Def = Entry->Register;
            Entry->Def = Insert(Load, 1, GetBitSize(LLVMTypeOf(Value)));
        } break;

        case LLVMShl: case LLVMLShr: case LLVMAShr:
        {
            nir_def *Amount = GetValue(LLVMGetOperand(Value, 1));
            if(Amount->BitSize != 32) Amount = Alu("u2u32", Amount);
            Entry->Def = Alu((Opcode == LLVMShl) ? "ishl" : (Opcode == LLVMLShr) ? "ushr" : "ishr", GetValue(LLVMGetOperand(Value, 0)), Amount);
        } break;

        case LLVMFNeg: Entry->Def = Alu("fneg", GetValue(LLVMGetOperand(Value, 0))); break;
        case LLVMICmp: case LLVMFCmp:
            Entry->Def = Compare(Value, GetValue(LLVMGetOperand(Value, 0)), GetValue(LLVMGetOperand(Value, 1))); break;

        case LLVMSelect:
        {
            Entry->Def = Alu("bcsel", GetValue(LLVMGetOperand(Value, 0)), GetValue(LLVMGetOperand(Value, 1)), GetValue(LLVMGetOperand(Value, 2)));
            for(u32 Index = 1; Index < 3; ++Index)
                if(!LLVMIsConstant(LLVMGetOperand(Value, Index)) && GetEntry(LLVMGetOperand(Value, Index))->IsArgumentPointer)
                    FailAt("a pointer to the arguments can't change", Value);
        } break;

        case LLVMZExt:   Entry->Def = Convert(FromBool ? "b2i" : "u2u", Value); break;
        case LLVMSExt:   Entry->Def = FromBool ? Alu("ineg", Convert("b2i", Value)) : Convert("i2i", Value); break;
        case LLVMUIToFP: Entry->Def = Convert(FromBool ? "b2f" : "u2f", Value); break;
        case LLVMSIToFP: Entry->Def = FromBool ? Alu("fneg", Convert("b2f", Value)) : Convert("i2f", Value); break;
        case LLVMFPToUI: Entry->Def = Convert("f2u", Value); break;
        case LLVMFPToSI: Entry->Def = Convert("f2i", Value); break;
        case LLVMTrunc:
        {
            if(GetBitSize(LLVMTypeOf(Value)) > 1) Entry->Def = Convert("u2u", Value);
            else
            {
                nir_def *Source = GetValue(LLVMGetOperand(Value, 0));
                Entry->Def = Alu("ine", Alu("iand", Source, Constant(1, Source->BitSize)), Constant(0, Source->BitSize));
            }
        } break;

        case LLVMBitCast: case LLVMFreeze: case LLVMAddrSpaceCast: case LLVMPtrToInt: case LLVMIntToPtr:
        {
            Entry->Def = GetValue(LLVMGetOperand(Value, 0));
            Entry->IsArgumentPointer = GetEntry(LLVMGetOperand(Value, 0))->IsArgumentPointer;
        } break;

        case LLVMGetElementPtr:
        {
            LLVMValueRef Base = LLVMGetOperand(Value, 0);
            Entry->IsArgumentPointer = !LLVMIsConstant(Base) && GetEntry(Base)->IsArgumentPointer;
            Entry->Def = PointerOffset(Value, Entry->IsArgumentPointer);
        } break;

        case LLVMLoad:
        {
            LLVMValueRef Pointer = LLVMGetOperand(Value, 0);
            u32 BitSize = GetBitSize(LLVMTypeOf(Value));
            if(GetEntry(Pointer)->IsArgumentPointer) Entry->Def = LoadArgument(GetValue(Pointer), BitSize);
            else
            {
                nir_intrinsic *Load = Intrinsic("load_global");
                Load->ComponentCount = 1;
                Load->Src[0].Def = GetValue(Pointer);
                SetIndex(Load, NIR_INDEX_ALIGN_MUL, LLVMGetAlignment(Value));
                Entry->Def = Insert(Load, 1, BitSize);
            }
        } break;

        case LLVMStore:
        {
            LLVMValueRef Pointer = LLVMGetOperand(Value, 1);
            if(GetEntry(Pointer)->IsArgumentPointer) FailAt("the arguments can't be written", Value);
            nir_intrinsic *Store = Intrinsic("store_global");
            Store->ComponentCount = 1;
            Store->Src[0].Def = GetValue(LLVMGetOperand(Value, 0));
            Store->Src[1].Def = GetValue(Pointer);
            SetIndex(Store, NIR_INDEX_WRITE_MASK, 1);
            SetIndex(Store, NIR_INDEX_ALIGN_MUL, LLVMGetAlignment(Value));
            Insert(Store);
        } break;

        case LLVMCall: Entry->Def = Call(Value); break;

        case LLVMBr:
        {
            LLVMBasicBlockRef Block = LLVMGetInstructionParent(Value);
            for(u32 Index = 0; Index < LLVMGetNumSuccessors(Value); ++Index) StorePhis(Block, LLVMGetSuccessor(Value, Index));
            nir_block *Target = GetEntry(LLVMGetSuccessor(Value, 0))->Block;
            if(LLVMIsConditional(Value)) Jump(Target, GetValue(LLVMGetCondition(Value)), GetEntry(LLVMGetSuccessor(Value, 1))->Block);
            else Jump(Target);
        } break;

        case LLVMRet: Jump(GlobalBuilder.Impl->EndBlock); break;

        default: FailAt("an instruction isn't supported", Value);
    }
}

internal void
DeclareArguments(LLVMValueRef Function)
{
    // the same layout as CUDA's, only that it starts at 0
    u32 Offset = 0;
    u32 Byval = LLVMGetEnumAttributeKindForName("byval", 5);
    for(u32 Index = 0; Index < LLVMCountParams(Function); ++Index)
    {
        LLVMValueRef Param = LLVMGetParam(Function, Index);
        LLVMAttributeRef Attribute = LLVMGetEnumAttributeAtIndex(Function, Index + 1, Byval);
        LLVMTypeRef Type = Attribute ? LLVMGetTypeAttributeValue(Attribute) : LLVMTypeOf(Param);
        Offset = (u32)AlignUp(Offset, LLVMABIAlignmentOfType(GlobalLayout, Type));
        value_entry *Entry = GetEntry(Param);
        Entry->IsArgumentPointer = (Attribute != 0);
        Entry->Def = Constant(Offset, 32);
        if(!Attribute) Entry->Def = LoadArgument(Entry->Def, GetBitSize(Type));
        Offset += (u32)LLVMABISizeOfType(GlobalLayout, Type);
    }
}

internal void
OrderBlocks(LLVMBasicBlockRef Block, LLVMBasicBlockRef *Order, u32 *Remaining)
{
    // reverse post order, so that values are computed before they're used
    value_entry *Entry = GetEntry(Block);
    if(Entry->Block) return;
    Entry->Block = nir_block_create(GlobalBuilder.Shader);
    LLVMValueRef Terminator = LLVMGetBasicBlockTerminator(Block);
    for(u32 Index = 0; Index < LLVMGetNumSuccessors(Terminator); ++Index) OrderBlocks(LLVMGetSuccessor(Terminator, Index), Order, Remaining);
    Order[--*Remaining] = Block;
}

int
main(int ArgCount, char **Args)
{
    if(ArgCount != 3) Fail("usage: nak_compiler <LLVM IR> <output>");

    LLVMContextRef Context = LLVMGetGlobalContext();
    LLVMMemoryBufferRef Buffer;
    LLVMModuleRef Module;
    char *Error;
    if(LLVMCreateMemoryBufferWithContentsOfFile(Args[1], &Buffer, &Error)) Fail("%s", Error);
    if(LLVMParseIRInContext(Context, Buffer, &Module, &Error)) Fail("%s", Error);
    GlobalLayout = LLVMGetModuleDataLayout(Module);

    LLVMValueRef Function = LLVMGetFirstFunction(Module);
    while(Function && LLVMIsDeclaration(Function)) Function = LLVMGetNextFunction(Function);
    if(!Function) Fail("there's no function in %s", Args[1]);

    nak_device_info Device = {};
    Device.ShaderModel = 120; // Blackwell
    Device.MaxWarpsPerSM = 48;
    nak_compiler *Compiler = nak_compiler_create(&Device);
    glsl_type_singleton_init_or_ref();
    GlobalBuilder = nir_builder_init_simple_shader(NIR_STAGE_COMPUTE, nak_nir_options(Compiler), "shader");
    u16 *ThreadGroupSize = (u16 *)((u8 *)GlobalBuilder.Shader + NIR_SHADER_THREAD_GROUP_SIZE);
    ThreadGroupSize[0] = ThreadGroupSize[1] = THREAD_GROUP_SIZE;
    ThreadGroupSize[2] = 1;

    // what comes from LLVM are blocks that jump to each other. Mesa finds the loops and ifs in there
    GlobalBuilder.Impl->Structured = false;
    u32 BlockCount = LLVMCountBasicBlocks(Function), First = BlockCount;
    LLVMBasicBlockRef *Order = (LLVMBasicBlockRef *)calloc(BlockCount, sizeof(LLVMBasicBlockRef));
    OrderBlocks(LLVMGetEntryBasicBlock(Function), Order, &First);

    DeclareArguments(Function);
    for(u32 Index = First; Index < BlockCount; ++Index)
    {
        for(LLVMValueRef Phi = LLVMGetFirstInstruction(Order[Index]); Phi && LLVMIsAPHINode(Phi); Phi = LLVMGetNextInstruction(Phi))
        {
            nir_intrinsic *Declare = Intrinsic("decl_reg");
            SetIndex(Declare, NIR_INDEX_COMPONENT_COUNT, 1);
            SetIndex(Declare, NIR_INDEX_BIT_SIZE, GetBitSize(LLVMTypeOf(Phi)));
            GetEntry(Phi)->Register = Insert(Declare, 1, 32);
        }
    }
    Jump(GetEntry(Order[First])->Block);

    for(u32 Index = First; Index < BlockCount; ++Index)
    {
        nir_block *Block = GetEntry(Order[Index])->Block;
        nir_control_node *Node = (nir_control_node *)Block;
        nir_list *Tail = &GlobalBuilder.Impl->BodyTail;
        Node->Parent = &GlobalBuilder.Impl->Node;
        Node->Node.Next = Tail;
        Node->Node.Previous = Tail->Previous;
        Tail->Previous->Next = &Node->Node;
        Tail->Previous = &Node->Node;

        GlobalBuilder.CursorType = NIR_CURSOR_AFTER_BLOCK;
        GlobalBuilder.Cursor = Block;
        for(LLVMValueRef Value = LLVMGetFirstInstruction(Order[Index]); Value; Value = LLVMGetNextInstruction(Value)) Translate(Value);
    }
    nir_lower_goto_ifs(GlobalBuilder.Shader);
    nir_lower_reg_intrinsics_to_ssa(GlobalBuilder.Shader);
    if(getenv("NAK_PRINT")) nir_print_shader(GlobalBuilder.Shader, stdout);

    nak_preprocess_nir(GlobalBuilder.Shader, Compiler);
    nak_shader_binary *Binary = nak_compile_shader(GlobalBuilder.Shader, false, Compiler, 0, 0);
    // the driver doesn't set up memory for these
    if(Binary->LocalMemorySize || Binary->CallStackSize) Fail("the shader needs a stack, it uses too many registers");
    if(Binary->SharedMemorySize) Fail("shared memory isn't supported");

    shader_header Header = {SHADER_MAGIC, Binary->CodeSize, Binary->RegisterCount, {THREAD_GROUP_SIZE, THREAD_GROUP_SIZE, 1}};
    FILE *File = fopen(Args[2], "wb");
    if(!File || (fwrite(&Header, sizeof(Header), 1, File) != 1) || (fwrite(Binary->Code, Binary->CodeSize, 1, File) != 1) || (fclose(File) != 0))
        Fail("can't write %s", Args[2]);
    printf("%s: %u instructions, %u registers\n", Args[2], Binary->InstructionCount, Binary->RegisterCount);
    return 0;
}
