// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <csignal>
#include <cstdlib>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <dynarmic/frontend/A32/a32_ir_emitter.h>
#include <dynarmic/frontend/A32/a32_types.h>
#include <cstring>
#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/optimization_flags.h>
#include "common/assert.h"
#include "common/microprofile.h"
#include "core/arm/dynarmic/arm_dynarmic.h"
#include "core/arm/dynarmic/arm_dynarmic_cp15.h"
#include "core/arm/dynarmic/arm_exclusive_monitor.h"
#include "core/arm/dynarmic/arm_tick_counts.h"
#include "core/arm/exception_handler.h"
#include "core/core.h"
#include "core/core_timing.h"
#ifdef ENABLE_GDBSTUB
#include "core/gdbstub/gdbstub.h"
#endif
#include "core/hle/kernel/svc.h"
#include "core/memory.h"
#include "core/strict_cache.h"
#include "core/strict_unmapped.h"

#ifndef SIGILL
constexpr u32 SIGILL = 4;
#endif

#ifndef SIGTRAP
constexpr u32 SIGTRAP = 5;
#endif

namespace Core {

// A JIT callback can see a stale R15 (the start of a translated block).
// Capture the executing instruction's PC, not the translator's fetch PC.
static thread_local VAddr strict_memory_pc;
static void SetStrictMemoryPC(u64 pc) {
    strict_memory_pc = static_cast<VAddr>(pc);
}

class DynarmicUserCallbacks final : public Dynarmic::A32::UserCallbacks {
public:
    explicit DynarmicUserCallbacks(ARM_Dynarmic& parent)
        : parent(parent), svc_context(parent.system), memory(parent.memory) {}
    ~DynarmicUserCallbacks() = default;

    std::optional<std::uint32_t> MemoryReadCode(VAddr vaddr) override {
        // Translation can look ahead; only an executed NoExecuteFault is fatal.
        if (Memory::StrictUnmapped::Enabled() && memory.FirstUnmappedCpuByte(vaddr, 4)) {
            return std::nullopt;
        }
        return memory.Read32OrNullopt(vaddr);
    }

    void CheckAccess(VAddr vaddr, size_t size, const char* access, bool allow_alias = true) {
        if (Memory::StrictUnmapped::Enabled()) [[unlikely]] {
            memory.CheckStrictCpuAccess(vaddr, size, strict_memory_pc, access, allow_alias);
        }
    }

    void CheckWrite(VAddr vaddr, size_t size, const char* access, bool allow_alias = true) {
        CheckAccess(vaddr, size, access, allow_alias);
        if (Memory::StrictUnmapped::WriteEnabled()) [[unlikely]] {
            memory.CheckStrictCpuWrite(vaddr, size, strict_memory_pc);
        }
    }

    std::uint8_t MemoryRead8(VAddr vaddr) override {
        CheckAccess(vaddr, 1, "read");
        return memory.Read8(vaddr);
    }
    std::uint16_t MemoryRead16(VAddr vaddr) override {
        CheckAccess(vaddr, 2, "read");
        return memory.Read16(vaddr);
    }
    std::uint32_t MemoryRead32(VAddr vaddr) override {
        CheckAccess(vaddr, 4, "read");
        return memory.Read32(vaddr);
    }
    std::uint64_t MemoryRead64(VAddr vaddr) override {
        CheckAccess(vaddr, 8, "read");
        return memory.Read64(vaddr);
    }

    void MemoryWrite8(VAddr vaddr, std::uint8_t value) override {
        CheckWrite(vaddr, 1, "write");
        memory.Write8(vaddr, value);
    }
    void MemoryWrite16(VAddr vaddr, std::uint16_t value) override {
        CheckWrite(vaddr, 2, "write");
        memory.Write16(vaddr, value);
    }
    void MemoryWrite32(VAddr vaddr, std::uint32_t value) override {
        CheckWrite(vaddr, 4, "write");
        memory.Write32(vaddr, value);
    }
    void MemoryWrite64(VAddr vaddr, std::uint64_t value) override {
        CheckWrite(vaddr, 8, "write");
        memory.Write64(vaddr, value);
    }

    bool MemoryWriteExclusive8(u32 vaddr, u8 value, u8 expected) override {
        CheckWrite(vaddr, 1, "write-exclusive", false);
        return memory.WriteExclusive8(vaddr, value, expected);
    }
    bool MemoryWriteExclusive16(u32 vaddr, u16 value, u16 expected) override {
        CheckWrite(vaddr, 2, "write-exclusive", false);
        return memory.WriteExclusive16(vaddr, value, expected);
    }
    bool MemoryWriteExclusive32(u32 vaddr, u32 value, u32 expected) override {
        CheckWrite(vaddr, 4, "write-exclusive", false);
        return memory.WriteExclusive32(vaddr, value, expected);
    }
    bool MemoryWriteExclusive64(u32 vaddr, u64 value, u64 expected) override {
        CheckWrite(vaddr, 8, "write-exclusive", false);
        return memory.WriteExclusive64(vaddr, value, expected);
    }

// Opt-in ARM + Thumb-1 alignment sentinel (ARMv6K has no Thumb-2). Included in DynarmicUserCallbacks.
// No guest state modifications. Fail closed before the unsafe instruction.
// This is a diagnostic host abort, NOT emulation of the ARM data-abort vector.
static void StrictAlignRecord(u32 pc, u32 instruction) {
    static const char* path = std::getenv("AZAHAR_STRICT_ALIGN_COVERAGE");
    if (!path || pc >= 0x400000)
        return;
    // Exact, collision-free PC set for code below 4 MiB.
    // Relaxed atomics also support Azahar configurations with concurrent cores.
    static std::array<std::atomic<u32>, 0x200000> seen{};
    auto& slot = seen[pc >> 1];
    if (slot.load(std::memory_order_relaxed) == instruction)
        return;
    if (slot.exchange(instruction, std::memory_order_relaxed) != instruction) {
        static std::FILE* out = std::fopen(path, "a");
        if (out) {
            std::fprintf(out, "%08x\t%08x\n", pc, instruction);
            std::fflush(out);
        }
    }
}

static void StrictAlignCheckThumb(u64 address, u64 location, u64 cpsr) {
    StrictAlignRecord(u32(location), u32(location >> 32));
    if (address & 3) {
        std::fprintf(stderr, "STRICT_ALIGN FAULT thumb1 pc=%08x instruction=%04x address=%08x cpsr=%08x\n",
                     u32(location), u32(location >> 32), u32(address), u32(cpsr));
        std::fflush(stderr);
        std::abort();
    }
}

static void StrictAlignCheck(u64 address, u64 location, u64 cpsr64) {
    const u32 w = u32(location >> 32), pc = u32(location), cpsr = u32(cpsr64);
    const bool n = cpsr >> 31, z = (cpsr >> 30) & 1,
               c = (cpsr >> 29) & 1, v = (cpsr >> 28) & 1;
    bool execute = false;
    switch (w >> 28) {
    case 0: execute = z; break;
    case 1: execute = !z; break;
    case 2: execute = c; break;
    case 3: execute = !c; break;
    case 4: execute = n; break;
    case 5: execute = !n; break;
    case 6: execute = v; break;
    case 7: execute = !v; break;
    case 8: execute = c && !z; break;
    case 9: execute = !c || z; break;
    case 10: execute = n == v; break;
    case 11: execute = n != v; break;
    case 12: execute = !z && n == v; break;
    case 13: execute = z || n != v; break;
    case 14: execute = true; break;
    default: break; // unconditional extension encodings are not covered
    }
    if (execute)
        StrictAlignRecord(pc, w);
    if (execute && (address & 3)) {
        std::fprintf(stderr, "STRICT_ALIGN FAULT pc=%08x instruction=%08x address=%08x cpsr=%08x\n",
                     pc, w, u32(address), cpsr);
        std::fflush(stderr);
        std::abort();
    }
}

void PreCodeTranslationHook(bool is_thumb, VAddr pc, Dynarmic::A32::IREmitter& ir) override {
    if (Memory::StrictUnmapped::Enabled() || Memory::StrictUnmapped::WriteEnabled()) {
        ir.CallHostFunction(&SetStrictMemoryPC, ir.Imm64(pc));
    }
    static const bool strict_align = Common::StrictDiagnosticEnabled("AZAHAR_STRICT_ALIGN");
    if (!strict_align) {
        return;
    }
    const auto code = MemoryReadCode(pc);
    if (!code)
        return;
    if (is_thumb) {
        // ARM11 supports Thumb-1 only: the only alignment-sensitive transfers
        // here are LDM/STM and PUSH/POP. No IT predication or Thumb-2 on v6K.
        const u32 h = *code & 0xffff;
        const bool multiple = (h & 0xf000) == 0xc000;
        const bool stack = (h & 0xf600) == 0xb400;
        if (multiple || stack) {
            const auto rn = static_cast<Dynarmic::A32::Reg>(stack ? 13 : ((h >> 8) & 7));
            ir.CallHostFunction(&StrictAlignCheckThumb, ir.ZeroExtendToLong(ir.GetRegister(rn)),
                                ir.Imm64((u64(h) << 32) | pc), ir.ZeroExtendToLong(ir.GetCpsr()));
        }
        return;
    }
    const u32 w = *code;
    if ((w >> 28) == 15)
        return;
    const bool multiple = (w & 0x0e000000) == 0x08000000;
    // MCRR/MRRC (VMOV between two GPRs and Dn) shares the coprocessor
    // major opcode but is NOT memory: exclude it before examining Rn.
    const bool pair_move = (w & 0x0fe00000) == 0x0c400000;
    const bool vfp = (w & 0x0e000e00) == 0x0c000a00 && !pair_move;
    const bool dual = (w & 0x0e100090) == 0x00000090 && ((w >> 5) & 3) >= 2;
    // Word SWP plus word/doubleword LDREX/STREX. Byte/halfword
    // variants have different alignment requirements: do not falsely demand
    // word alignment for them.
    const u32 sync_op = (w >> 20) & 0xff;
    const bool sync = (w & 0x0f0000f0) == 0x01000090 &&
        (sync_op == 0x10 || sync_op == 0x18 || sync_op == 0x19 || sync_op == 0x1a || sync_op == 0x1b);
    if (!multiple && !vfp && !dual && !sync)
        return;
    auto address = ir.GetRegister(static_cast<Dynarmic::A32::Reg>((w >> 16) & 15));
    // Multiple and VFP offsets are multiples of four: base residue suffices.
    // LDRD/STRD can have arbitrary immediate/register pre-index offsets.
    if (dual && (w & (1u << 24))) {
        const auto offset = (w & (1u << 22))
            ? ir.Imm32(((w >> 4) & 0xf0) | (w & 15))
            : ir.GetRegister(static_cast<Dynarmic::A32::Reg>(w & 15));
        address = Dynarmic::IR::U32((w & (1u << 23)) ? ir.Add(address, offset) : ir.Sub(address, offset));
    }
    ir.CallHostFunction(&StrictAlignCheck, ir.ZeroExtendToLong(address),
                        ir.Imm64((u64(w) << 32) | pc), ir.ZeroExtendToLong(ir.GetCpsr()));
}

    void InterpreterFallback(VAddr pc, std::size_t num_instructions) override {
        // Should never happen.
        UNREACHABLE_MSG("InterpeterFallback reached with pc = 0x{:08x}, code = 0x{:08x}, num = {}",
                        pc, MemoryReadCode(pc).value(), num_instructions);
    }

    void CallSVC(std::uint32_t swi) override {
        svc_context.CallSVC(swi);
    }

    void ExceptionRaised(VAddr pc, Dynarmic::A32::Exception exception) override {
        if (exception == Dynarmic::A32::Exception::NoExecuteFault &&
            Memory::StrictUnmapped::Enabled()) {
            const size_t size = (parent.GetCPSR() & (1 << 5)) ? 2 : 4;
            const auto missing = memory.FirstUnmappedCpuByte(pc, size);
            Memory::StrictUnmapped::Fault("execute", pc, missing.value_or(pc), size);
        }
        switch (exception) {
        case Dynarmic::A32::Exception::UndefinedInstruction:
        case Dynarmic::A32::Exception::UnpredictableInstruction:
        case Dynarmic::A32::Exception::DecodeError:
        case Dynarmic::A32::Exception::NoExecuteFault:
            break;
        case Dynarmic::A32::Exception::Breakpoint:
#ifdef ENABLE_GDBSTUB
            if (GDBStub::IsConnected()) {
                parent.SetPC(pc);
                parent.ServeBreak(SIGTRAP);
                return;
            }
#endif
            break;
        case Dynarmic::A32::Exception::SendEvent:
        case Dynarmic::A32::Exception::SendEventLocal:
        case Dynarmic::A32::Exception::WaitForInterrupt:
        case Dynarmic::A32::Exception::WaitForEvent:
        case Dynarmic::A32::Exception::Yield:
        case Dynarmic::A32::Exception::PreloadData:
        case Dynarmic::A32::Exception::PreloadDataWithIntentToWrite:
        case Dynarmic::A32::Exception::PreloadInstruction:
            return;
        }

        static constexpr auto ExceptionToString = [](Dynarmic::A32::Exception e) -> std::string {
            switch (e) {
            case Dynarmic::A32::Exception::UndefinedInstruction:
                return "UndefinedInstruction";
            case Dynarmic::A32::Exception::UnpredictableInstruction:
                return "UnpredictableInstruction";
            case Dynarmic::A32::Exception::DecodeError:
                return "DecodeError";
            case Dynarmic::A32::Exception::NoExecuteFault:
                return "NoExecuteFault";
            case Dynarmic::A32::Exception::Breakpoint:
                return "Breakpoint";
            default:
                return fmt::format("Unknown({})", e);
            }
        };

        parent.SetPC(pc);
#ifdef ENABLE_GDBSTUB
        if (GDBStub::IsConnected()) {
            parent.ServeBreak(SIGILL);
        } else
#endif
        {
            Core::ExceptionType exc_type;
            switch (exception) {
            case Dynarmic::A32::Exception::UndefinedInstruction:
            case Dynarmic::A32::Exception::UnpredictableInstruction:
            case Dynarmic::A32::Exception::DecodeError:
            case Dynarmic::A32::Exception::NoExecuteFault:
                exc_type = Core::ExceptionType::UndefinedInstruction;
                break;
            case Dynarmic::A32::Exception::Breakpoint:
                exc_type = Core::ExceptionType::Break;
                break;
            default:
                exc_type = Core::ExceptionType::UndefinedInstruction;
                break;
            }
            Core::LogException(parent.system, exc_type);
        }
    }

    void AddTicks(std::uint64_t ticks) override {
        parent.GetTimer().AddTicks(ticks);
    }
    std::uint64_t GetTicksRemaining() override {
        s64 ticks = parent.GetTimer().GetDowncount();
        return static_cast<u64>(ticks <= 0 ? 0 : ticks);
    }
    std::uint64_t GetTicksForCode(bool is_thumb, VAddr, std::uint32_t instruction) override {
        return Core::TicksForInstruction(is_thumb, instruction);
    }

    ARM_Dynarmic& parent;
    Kernel::SVCContext svc_context;
    Memory::MemorySystem& memory;
};

ARM_Dynarmic::ARM_Dynarmic(Core::System& system_, Memory::MemorySystem& memory_, u32 core_id_,
                           std::shared_ptr<Core::Timing::Timer> timer_,
                           Core::ExclusiveMonitor& exclusive_monitor_)
    : ARM_Interface(core_id_, timer_), system(system_), memory(memory_),
      cb(std::make_unique<DynarmicUserCallbacks>(*this)),
      exclusive_monitor{dynamic_cast<Core::DynarmicExclusiveMonitor&>(exclusive_monitor_)} {
    SetPageTable(memory.GetCurrentPageTable());
}

ARM_Dynarmic::~ARM_Dynarmic() = default;

MICROPROFILE_DEFINE(ARM_Jit, "ARM JIT", "ARM JIT", MP_RGB(255, 64, 64));

void ARM_Dynarmic::Run() {
    ASSERT(memory.GetCurrentPageTable() == current_page_table);
    MICROPROFILE_SCOPE(ARM_Jit);
    if (break_flag) [[unlikely]] {
        return;
    }

    jit->Run();
}

void ARM_Dynarmic::Step() {
    if (break_flag) [[unlikely]] {
        return;
    }

    jit->Step();
}

void ARM_Dynarmic::SetPC(u32 pc) {
    jit->Regs()[15] = pc;
}

u32 ARM_Dynarmic::GetPC() const {
    return jit->Regs()[15];
}

u32 ARM_Dynarmic::GetReg(int index) const {
    return jit->Regs()[index];
}

void ARM_Dynarmic::SetReg(int index, u32 value) {
    jit->Regs()[index] = value;
}

u32 ARM_Dynarmic::GetVFPReg(int index) const {
    return jit->ExtRegs()[index];
}

void ARM_Dynarmic::SetVFPReg(int index, u32 value) {
    jit->ExtRegs()[index] = value;
}

u32 ARM_Dynarmic::GetVFPSystemReg(VFPSystemRegister reg) const {
    switch (reg) {
    case VFP_FPSCR:
        return jit->Fpscr();
    case VFP_FPEXC:
        return fpexc;
    default:
        UNREACHABLE_MSG("Unknown VFP system register: {}", reg);
    }

    return UINT_MAX;
}

void ARM_Dynarmic::SetVFPSystemReg(VFPSystemRegister reg, u32 value) {
    switch (reg) {
    case VFP_FPSCR:
        jit->SetFpscr(value);
        return;
    case VFP_FPEXC:
        fpexc = value;
        return;
    default:
        UNREACHABLE_MSG("Unknown VFP system register: {}", reg);
    }
}

u32 ARM_Dynarmic::GetCPSR() const {
    return jit->Cpsr();
}

void ARM_Dynarmic::SetCPSR(u32 cpsr) {
    jit->SetCpsr(cpsr);
}

u32 ARM_Dynarmic::GetCP15Register(CP15Register reg) const {
    switch (reg) {
    case CP15_THREAD_UPRW:
        return cp15_state.cp15_thread_uprw;
    case CP15_THREAD_URO:
        return cp15_state.cp15_thread_uro;
    default:
        UNREACHABLE_MSG("Unknown CP15 register: {}", reg);
    }

    return 0;
}

void ARM_Dynarmic::SetCP15Register(CP15Register reg, u32 value) {
    switch (reg) {
    case CP15_THREAD_UPRW:
        cp15_state.cp15_thread_uprw = value;
        return;
    case CP15_THREAD_URO:
        cp15_state.cp15_thread_uro = value;
        return;
    default:
        UNREACHABLE_MSG("Unknown CP15 register: {}", reg);
    }
}

void ARM_Dynarmic::SaveContext(ThreadContext& ctx) {
    ctx.cpu_registers = jit->Regs();
    ctx.cpsr = jit->Cpsr();
    ctx.fpu_registers = jit->ExtRegs();
    ctx.fpscr = jit->Fpscr();
    ctx.fpexc = fpexc;
}

void ARM_Dynarmic::LoadContext(const ThreadContext& ctx) {
    jit->Regs() = ctx.cpu_registers;
    jit->SetCpsr(ctx.cpsr);
    jit->ExtRegs() = ctx.fpu_registers;
    jit->SetFpscr(ctx.fpscr);
    fpexc = ctx.fpexc;
}

void ARM_Dynarmic::PrepareReschedule() {
    if (jit->IsExecuting()) {
        jit->HaltExecution();
    }
}

void ARM_Dynarmic::ClearInstructionCache() {
    for (const auto& j : jits) {
        j.second->ClearCache();
    }
}

void ARM_Dynarmic::InvalidateCacheRange(u32 start_address, std::size_t length) {
    jit->InvalidateCacheRange(start_address, length);
}

void ARM_Dynarmic::ClearExclusiveState() {
    jit->ClearExclusiveState();
}

std::shared_ptr<Memory::PageTable> ARM_Dynarmic::GetPageTable() const {
    return current_page_table;
}

void ARM_Dynarmic::SetPageTable(const std::shared_ptr<Memory::PageTable>& page_table) {
    if (jit && page_table == current_page_table) {
        return;
    }
    current_page_table = page_table;
    ThreadContext ctx{};
    if (jit) {
        SaveContext(ctx);
    }

    auto iter = jits.find(current_page_table);
    if (iter != jits.end()) {
        jit = iter->second.get();
        LoadContext(ctx);
        return;
    }

    auto new_jit = MakeJit();
    jit = new_jit.get();
    LoadContext(ctx);
    jits.emplace(current_page_table, std::move(new_jit));
}

void ARM_Dynarmic::ServeBreak([[maybe_unused]] int signal) {
#ifdef ENABLE_GDBSTUB
    GDBStub::Break(signal);
#endif
}

std::unique_ptr<Dynarmic::A32::Jit> ARM_Dynarmic::MakeJit() {
    Dynarmic::A32::UserConfig config;
    config.callbacks = cb.get();
    static const bool strict_write = Common::StrictDiagnosticEnabled("AZAHAR_STRICT_WRITE");
    if (current_page_table && !strict_write &&
        !Memory::strict_cache_enabled && !Memory::StrictUnmapped::Enabled()) {
        config.page_table = &current_page_table->GetPointerArray();
    }
    config.coprocessors[15] = std::make_shared<DynarmicCP15>(cp15_state);
    config.define_unpredictable_behaviour = true;

    // Multi-process state
    config.processor_id = GetID();
    config.global_monitor = &exclusive_monitor.monitor;

    return std::make_unique<Dynarmic::A32::Jit>(config);
}

} // namespace Core
