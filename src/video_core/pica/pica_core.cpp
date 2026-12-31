// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <cmath>
#include "common/alignment.h"
#include "common/arch.h"
#include "common/archives.h"
#include "common/microprofile.h"
#include "common/scope_exit.h"
#include "common/strict_diagnostics.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/memory.h"
#include "core/strict_cache.h"
#include "video_core/debug_utils/debug_utils.h"
#include "video_core/pica/pica_core.h"
#include "video_core/pica/strict_extent.h"
#include "video_core/pica/vertex_loader.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/shader/shader.h"
#include "video_core/shader/shader_interpreter.h"
#include "video_core/texture/texture_decode.h"
#include "video_core/texture_trace.h"

namespace Pica {

MICROPROFILE_DEFINE(GPU_Drawing, "GPU", "Drawing", MP_RGB(50, 50, 240));

using namespace DebugUtils;

// Class representing implementation details of each internal register
// The set/get pattern is used instead of a bitfield union to allow
// constexpr evaluation.
class RegImplInfo {
private:
    using NeedsSpecialHandlingBF = BitField<0, 1, u16>;
    using SupportsBatchBF = BitField<1, 1, u16>;
    using RegsUntilSpecialBF = BitField<2, 14, u16>;

    u16 raw{};

public:
    constexpr bool NeedsSpecialHandling() const {
        return NeedsSpecialHandlingBF::ExtractValue(raw) != 0;
    }

    constexpr void SetNeedsSpecialHandling() {
        raw = (raw & ~NeedsSpecialHandlingBF::mask) | NeedsSpecialHandlingBF::FormatValue(1);
    }

    constexpr bool SupportsBatch() const {
        return SupportsBatchBF::ExtractValue(raw) != 0;
    }

    constexpr void SetSupportsBatch() {
        raw = (raw & ~SupportsBatchBF::mask) | SupportsBatchBF::FormatValue(1);
    }

    constexpr u16 RegsUntilSpecial() const {
        return RegsUntilSpecialBF::ExtractValue(raw);
    }

    constexpr void SetRegsUntilSpecial(u16 value) {
        raw = (raw & ~RegsUntilSpecialBF::mask) | RegsUntilSpecialBF::FormatValue(value);
    }
};

union CommandHeader {
    u32 hex;
    BitField<0, 16, u32> cmd_id;
    BitField<16, 4, u32> parameter_mask;
    BitField<20, 8, u32> extra_data_length;
    BitField<31, 1, u32> group_commands;
};
static_assert(sizeof(CommandHeader) == sizeof(u32), "CommandHeader has incorrect size!");

static StrictExtent::Viewport ExtentViewport(const RasterizerRegs& regs) {
    return {f24::FromRaw(regs.viewport_size_x).ToFloat32(),
            f24::FromRaw(regs.viewport_size_y).ToFloat32(), static_cast<float>(regs.viewport_corner.x),
            static_cast<float>(regs.viewport_corner.y)};
}

PicaCore::PicaCore(Memory::MemorySystem& memory_, std::shared_ptr<DebugContext> debug_context_)
    : memory{memory_}, debug_context{std::move(debug_context_)},
      geometry_pipeline{regs.internal, gs_unit, gs_setup},
      shader_engine{CreateEngine(Settings::values.use_shader_jit.GetValue())} {
    InitializeRegs();
    dirty_regs.SetAllDirty();

    const auto set_vertex_handlers = [this]<bool strict>() {
        const auto submit_vertex = [this](const AttributeBuffer& buffer) {
            const auto add_triangle = [this](const OutputVertex& v0, const OutputVertex& v1,
                                             const OutputVertex& v2) {
                if constexpr (strict) {
                    const auto& r = regs.internal.rasterizer;
                    const auto vp = ExtentViewport(r);
                    if (vp.MayReachLimit()) {
                        const auto position = [](const Common::Vec4<f24>& v) {
                            return StrictExtent::Position{v.x.ToFloat32(), v.y.ToFloat32(),
                                                          v.z.ToFloat32(), v.w.ToFloat32()};
                        };
                        const auto clip = position(r.GetClipCoef());
                        const auto hit = StrictExtent::FindLimitVertex(
                            vp, {position(v0.pos), position(v1.pos), position(v2.pos)},
                            r.clip_enable ? &clip : nullptr);
                        if (hit) {
                            LOG_WARNING(HW_GPU,
                                        "STRICT_EXTENT drop window=({:.5f},{:.5f}) PICA list={:#x} cursor_word={:#x}",
                                        (*hit)[0], (*hit)[1], cmd_list.addr, cmd_list.current_index);
                            return;
                        }
                    }
                }
                rasterizer->AddTriangle(v0, v1, v2);
            };
            primitive_assembler.SubmitVertex(output_map.Make(buffer), add_triangle);
        };
        gs_unit.SetVertexHandlers(submit_vertex, [this]() { primitive_assembler.SetWinding(); });
        geometry_pipeline.SetVertexHandler(submit_vertex);
    };
    if (StrictExtent::Enabled()) {
        set_vertex_handlers.operator()<true>();
    } else {
        set_vertex_handlers.operator()<false>();
    }

    primitive_assembler.Reconfigure(PipelineRegs::TriangleTopology::List);
}

PicaCore::~PicaCore() = default;

void PicaCore::InitializeRegs() {
    // Values initialized by GSP
    regs.internal.irq_autostop = 1;
    regs.internal.irq_mask = 0xFFFFFFF0;
    // Older versions of libctru didn't initialize this, initialize it here to avoid endless black
    // screen. Not needed on actual hardware due to previous software already having set it up
    regs.internal.irq_compare = 0x12345678;

    auto& framebuffer_top = regs.framebuffer_config[0];
    auto& framebuffer_sub = regs.framebuffer_config[1];

    // Set framebuffer defaults from nn::gx::Initialize
    framebuffer_top.address_left1 = 0x181E6000;
    framebuffer_top.address_left2 = 0x1822C800;
    framebuffer_top.address_right1 = 0x18273000;
    framebuffer_top.address_right2 = 0x182B9800;
    framebuffer_sub.address_left1 = 0x1848F000;
    framebuffer_sub.address_left2 = 0x184C7800;

    framebuffer_top.width.Assign(240);
    framebuffer_top.height.Assign(400);
    framebuffer_top.stride = 3 * 240;
    framebuffer_top.color_format.Assign(PixelFormat::RGB8);
    framebuffer_top.active_fb = 0;

    framebuffer_sub.width.Assign(240);
    framebuffer_sub.height.Assign(320);
    framebuffer_sub.stride = 3 * 240;
    framebuffer_sub.color_format.Assign(PixelFormat::RGB8);
    framebuffer_sub.active_fb = 0;

    // Tales of Abyss expects this register to have the following default values.
    auto& gs = regs.internal.gs;
    gs.max_input_attribute_index.Assign(1);
    gs.shader_mode.Assign(ShaderRegs::ShaderMode::VS);
}

void PicaCore::BindRasterizer(VideoCore::RasterizerInterface* rasterizer) {
    this->rasterizer = rasterizer;
}

void PicaCore::SetInterruptHandler(Service::GSP::InterruptHandler& signal_interrupt) {
    this->signal_interrupt = signal_interrupt;
}

static consteval std::array<RegImplInfo, RegsInternal::NUM_REGS> BuildRegImplFlagsLUT() {
    std::array<RegImplInfo, RegsInternal::NUM_REGS> table{};

    // Marks the register as needing special handling.
    const auto mark_special = [&table](u32 index) { table[index].SetNeedsSpecialHandling(); };

    // Marks the register as supporting batch writes.
    const auto mark_batch = [&table](u32 index) { table[index].SetSupportsBatch(); };

    // Single registers
    mark_special(PICA_REG_INDEX(irq_request));
    mark_special(PICA_REG_INDEX(pipeline.triangle_topology));
    mark_special(PICA_REG_INDEX(pipeline.restart_primitive));
    mark_special(PICA_REG_INDEX(pipeline.vs_default_attributes_setup.index));
    mark_special(PICA_REG_INDEX(pipeline.trigger_draw));
    mark_special(PICA_REG_INDEX(pipeline.trigger_draw_indexed));
    mark_special(PICA_REG_INDEX(gs.bool_uniforms));
    mark_special(PICA_REG_INDEX(vs.output_mask));
    mark_special(PICA_REG_INDEX(vs.bool_uniforms));
    mark_special(PICA_REG_INDEX(texturing.gas_acc_max));
    mark_special(PICA_REG_INDEX(framebuffer.gas.lut_data));
    mark_batch(PICA_REG_INDEX(framebuffer.gas.lut_data));
    mark_special(PICA_REG_INDEX(framebuffer.gas.acc_max_feedback));

    // Array based registers
    for (u32 i = 0; i < 2; ++i) {
        mark_special(PICA_REG_INDEX(pipeline.command_buffer.trigger[0]) + i);
    }
    for (u32 i = 0; i < 3; ++i) {
        mark_special(PICA_REG_INDEX(pipeline.vs_default_attributes_setup.set_value[0]) + i);
        mark_batch(PICA_REG_INDEX(pipeline.vs_default_attributes_setup.set_value[0]) + i);
    }
    for (u32 i = 0; i < 4; ++i) {
        mark_special(PICA_REG_INDEX(vs.int_uniforms[0]) + i);
        mark_special(PICA_REG_INDEX(gs.int_uniforms[0]) + i);
    }
    for (u32 i = 0; i < 8; ++i) {
        mark_special(PICA_REG_INDEX(gs.uniform_setup.set_value[0]) + i);
        mark_batch(PICA_REG_INDEX(gs.uniform_setup.set_value[0]) + i);
        mark_special(PICA_REG_INDEX(vs.uniform_setup.set_value[0]) + i);
        mark_batch(PICA_REG_INDEX(vs.uniform_setup.set_value[0]) + i);
        mark_special(PICA_REG_INDEX(gs.program.set_word[0]) + i);
        mark_batch(PICA_REG_INDEX(gs.program.set_word[0]) + i);
        mark_special(PICA_REG_INDEX(vs.program.set_word[0]) + i);
        mark_batch(PICA_REG_INDEX(vs.program.set_word[0]) + i);
        mark_special(PICA_REG_INDEX(gs.swizzle_patterns.set_word[0]) + i);
        mark_batch(PICA_REG_INDEX(gs.swizzle_patterns.set_word[0]) + i);
        mark_special(PICA_REG_INDEX(vs.swizzle_patterns.set_word[0]) + i);
        mark_batch(PICA_REG_INDEX(vs.swizzle_patterns.set_word[0]) + i);
        mark_special(PICA_REG_INDEX(lighting.lut_data[0]) + i);
        mark_batch(PICA_REG_INDEX(lighting.lut_data[0]) + i);
        mark_special(PICA_REG_INDEX(texturing.fog_lut_data[0]) + i);
        mark_batch(PICA_REG_INDEX(texturing.fog_lut_data[0]) + i);
        mark_special(PICA_REG_INDEX(texturing.proctex_lut_data[0]) + i);
        mark_batch(PICA_REG_INDEX(texturing.proctex_lut_data[0]) + i);
    }

    // Build distances to next special register.
    u16 regs_since_special = std::numeric_limits<u16>::max();
    for (size_t i = RegsInternal::NUM_REGS; i-- > 0;) {
        if (table[i].NeedsSpecialHandling()) {
            regs_since_special = 0;
        }
        table[i].SetRegsUntilSpecial(regs_since_special);
        if (regs_since_special != std::numeric_limits<u16>::max()) {
            regs_since_special++;
        }
    }

    return table;
}

static constexpr std::array<RegImplInfo, RegsInternal::NUM_REGS> reg_impl_flags_lut =
    BuildRegImplFlagsLUT();

// Expand a 4-bit mask to 4-byte mask, e.g. 0b0101 -> 0x00FF00FF
static constexpr std::array<u32, 16> ExpandBitsToBytes = {
    0x00000000, 0x000000ff, 0x0000ff00, 0x0000ffff, 0x00ff0000, 0x00ff00ff, 0x00ffff00, 0x00ffffff,
    0xff000000, 0xff0000ff, 0xff00ff00, 0xff00ffff, 0xffff0000, 0xffff00ff, 0xffffff00, 0xffffffff,
};

/**
 * This is the main loop for processing GPU command lists. On Azahar, it's the most
 * CPU expensive function (excluding the inner Draw calls) due to applications submitting
 * 10-50 command lists per frame, each with hundreds of commands in them. For this reason,
 * it is important that this function is well optimized to reduce the load on the CPU.
 *
 * Each command in the list has the following properties:
 *  - Commands come in [value (32 bit), header (32 bit)] pairs, most of the time.
 *  - The register ID that the 32 bit value should be written to is stored in the header.
 *  - The mask of bits that should be written comes in the header
 *    (to be able to write individual bytes of the 4-byte register)
 *  - Commands can have an extra length N, which means that N extra words follow
 *    after the header word.
 *    - If group_command is set in the header, N sequential registers are
 *      written to starting from the ID + 1 specified in the header.
 *    - If group_command is not set, the same register is written
 *      to with the N extra words. This is used for things like shader uploads
 *      which has a single register ID.
 *
 * Regarding implementation details, we store all register values in an array,
 * as well as a dirty array to indicate which registers have changed since
 * the last draw. Some registers need special handling, as they are "trigger"
 * registers that start the draw, or store the data in the shader units.
 *
 * To be able to determine if a register is special, we use a lookup table
 * generated by BuildRegImplFlagsLUT(). This allows determining if a register
 * is special or not in O(1). This LUT also determines if a register has
 * support for batch handling (extra_data_length != 0 && group_command == 0)
 * and the amount of commands away from the next special register, useful for
 * sequential writes (extra_data_length != 0 && group_command == 1).
 *
 * As much as possible, we want to target the following optimizations:
 *  - We should prevent branches and jumps to functions if they are not needed.
 *  - We should clearly separate special command handling from normal commands
 *    that are much cheaper to handle.
 *  - Commands with extra length should be processed in batch if possible.
 *  - Vectorization should be used as much as possible.
 *
 * On the other hand, if PICA debugging is enabled we should avoid optimizations
 * that would make debugging more complicated.
 */
static const bool strict_cmdlist = Common::StrictDiagnosticEnabled("AZAHAR_STRICT_PICA_CMDLIST");

// A segment can tail-jump to another buffer. Only the end of the execution
// chain must terminate; recorder fragments are not submissions.
static void CheckCommandSegment(Memory::MemorySystem& memory, PAddr list, u32 size,
                                const u8* head) {
    if ((list % 8) != 0 || (size % 16) != 0 || size == 0 || !head ||
        u64{list} + size > (u64{1} << 32) ||
        reinterpret_cast<std::uintptr_t>(memory.GetPhysicalPointer(list + size - 1)) !=
            reinterpret_cast<std::uintptr_t>(head) + size - 1) {
        LOG_CRITICAL(HW_GPU, "STRICT_PICA_CMDLIST shape list_pa={:#010x} size={}", list, size);
        std::abort();
    }
    if ((list % 16) != 0) {
        LOG_WARNING(HW_GPU, "STRICT_PICA_CMDLIST base not 16-byte aligned list_pa={:#010x}", list);
    }
}

void PicaCore::ProcessCmdList(PAddr list, u32 size) [[hot]] {
    const u8* head = memory.GetPhysicalPointer(list);
    if (strict_cmdlist) [[unlikely]] {
        CheckCommandSegment(memory, list, size, head);
    }
    if (Memory::strict_cache_enabled) [[unlikely]] {
        memory.DiagnoseDeviceRead(list, size, "PICA commands", list);
    }
    cmd_list.Reset(list, head, size);

    bool stop_requested = false;
    bool skip_fast_path = false;
    while (cmd_list.current_index < cmd_list.length) {
        if (stop_requested) [[unlikely]] {
            break;
        }
        if (cmd_list.current_index % 2 != 0) {
            cmd_list.current_index++;
        }
        // Only the last packet's padding word was left.
        if (strict_cmdlist && cmd_list.current_index >= cmd_list.length) [[unlikely]] {
            break;
        }

        // Early path that processes commands in batches of 4. If any of the commands
        // needs special handling or has extra length it stops and falls back to the
        // slower path. This pattern allows the compiler to auto-vectorize the function
        // if the current ISA allows it (that's why we process in batches of 4
        // as most SIMD operations work with 128 bit registers). MSVC is not able to
        // auto-vectorize this part with SSE4.2, due to the LUT read, instead it just
        // unrolls the loop. Other ISAs and/or compilers may be able to do it,
        // that's why it was decided to keep the structure like this.
        if (!debug_context) [[likely]] {
            if (!skip_fast_path) {
                constexpr u32 batch_size = 4;
                u32 index = cmd_list.current_index;
                u32 ids[batch_size], values[batch_size], masks[batch_size];
                u32 run = 0;

                while (run < batch_size && index + 1 < cmd_list.length) {
                    const u32 value = cmd_list.head[index];
                    const CommandHeader header{cmd_list.head[index + 1]};

                    // If extra handling is needed stop and fallback to slower path.
                    if (header.extra_data_length != 0 || header.cmd_id >= RegsInternal::NUM_REGS ||
                        reg_impl_flags_lut[header.cmd_id].NeedsSpecialHandling()) {
                        skip_fast_path = true;
                        break;
                    }

                    ids[run] = header.cmd_id;
                    values[run] = value;
                    masks[run] = header.parameter_mask;
                    ++run;
                    index += 2;
                }

                // Process the commands that we have read so far (up to 4).
                if (run > 0) {
                    delay_generator.AddCommands(run);
                    for (u32 i = 0; i < run; ++i) {
                        const u32 id = ids[i];
                        const u32 write_mask = ExpandBitsToBytes[masks[i]];
                        regs.internal.reg_array[id] =
                            (regs.internal.reg_array[id] & ~write_mask) | (values[i] & write_mask);
                        dirty_regs.Set(id);
                    }
                    cmd_list.current_index = index;

                    // Continue from the while loop in case we reached the end of the list.
                    continue;
                }
            }
        }
        // Slow path, command needs special handling.

        skip_fast_path = false;

        if (strict_cmdlist) [[unlikely]] {
            const u32 left = cmd_list.length - cmd_list.current_index;
            if (left < 2 ||
                CommandHeader{cmd_list.head[cmd_list.current_index + 1]}.extra_data_length > left - 2) {
                LOG_CRITICAL(HW_GPU, "STRICT_PICA_CMDLIST truncated packet command_pa={:#010x}",
                             cmd_list.addr + 4 * cmd_list.current_index);
                std::abort();
            }
        }

        // Read the header and the value to write.
        const u32 value = cmd_list.head[cmd_list.current_index++];
        const CommandHeader header{cmd_list.head[cmd_list.current_index++]};

        // Write to the requested PICA register.
        WriteInternalReg(header.cmd_id, value, header.parameter_mask, stop_requested);

        // Write any extra paramters as well.
        const u32 count = header.extra_data_length;
        if (count == 0)
            continue;

        if (debug_context) [[unlikely]] {
            // Fallback to per word register writes if debugging is
            // enabled.
            for (u32 i = 0; i < count; ++i) {
                if (stop_requested) [[unlikely]] {
                    break;
                }
                const u32 cmd = header.cmd_id + (header.group_commands ? i + 1 : 0);
                const u32 extra_value = cmd_list.head[cmd_list.current_index++];
                WriteInternalReg(cmd, extra_value, header.parameter_mask, stop_requested);
            }
        } else {
            // Handle commands with extra length.
            const u32* extra = &cmd_list.head[cmd_list.current_index];
            cmd_list.current_index += count;

            if (!header.group_commands) {
                // Same register written count times in a row (program/swizzle upload, LUT, etc.).
                WriteInternalRegBatch(header.cmd_id, extra, count, header.parameter_mask,
                                      stop_requested);
            } else {
                // Sequential registers written from header.cmd_id+1 to header.cmd_id+count.
                WriteInternalRegSequential(header.cmd_id + 1, extra, count, header.parameter_mask,
                                           stop_requested);
            }
        }
    }
    if (strict_cmdlist && !stop_requested && regs.internal.irq_autostop) [[unlikely]] {
        LOG_WARNING(HW_GPU,
                    "STRICT_PICA_CMDLIST no effective FINALIZE start_pa={:#010x} end_pa={:#010x}",
                    list, cmd_list.addr + 4 * cmd_list.current_index);
    }
}

static bool any_byte_match(u32 a, u32 b) {
    return ((a & 0xFF) == (b & 0xFF)) || (((a >> 8) & 0xFF) == ((b >> 8) & 0xFF)) ||
           (((a >> 16) & 0xFF) == ((b >> 16) & 0xFF)) || (((a >> 24) & 0xFF) == ((b >> 24) & 0xFF));
}

static const bool strict_finite = Common::StrictDiagnosticEnabled("AZAHAR_STRICT_PICA_FINITE");

static void CheckFiniteVector(const Common::Vec4<f24>& v, const char* kind, u32 index,
                              PAddr cursor) {
    for (u32 lane = 0; lane < 4; ++lane) {
        if (!std::isfinite(v[lane].ToFloat32())) {
            LOG_WARNING(HW_GPU,
                        "STRICT_PICA_FINITE {} index={} lane={} cmd_cursor={:#010x}",
                        kind, index, lane, cursor);
        }
    }
}

static void CheckFiniteUniforms(const ShaderSetup& setup, const char* stage, u32 first, u32 count,
                                PAddr cursor) {
    for (u32 i = first; i < first + count; ++i) {
        CheckFiniteVector(setup.uniforms.f[i], stage, i, cursor);
    }
}

// Handle registers which our backend support batch writes.
void PicaCore::HandleSpecialRegBatch(u32 id, const u32* values, u32 count) {
    switch (id) {
    case PICA_REG_INDEX(pipeline.vs_default_attributes_setup.set_value[0]):
    case PICA_REG_INDEX(pipeline.vs_default_attributes_setup.set_value[1]):
    case PICA_REG_INDEX(pipeline.vs_default_attributes_setup.set_value[2]): {
        for (u32 i = 0; i < count; i++) {
            SubmitImmediate(values[i]);
        }
        break;
    }
    case PICA_REG_INDEX(gs.uniform_setup.set_value[0]):
    case PICA_REG_INDEX(gs.uniform_setup.set_value[1]):
    case PICA_REG_INDEX(gs.uniform_setup.set_value[2]):
    case PICA_REG_INDEX(gs.uniform_setup.set_value[3]):
    case PICA_REG_INDEX(gs.uniform_setup.set_value[4]):
    case PICA_REG_INDEX(gs.uniform_setup.set_value[5]):
    case PICA_REG_INDEX(gs.uniform_setup.set_value[6]):
    case PICA_REG_INDEX(gs.uniform_setup.set_value[7]): {
        const auto range = gs_setup.WriteUniformFloatRegRange(regs.internal.gs, values, count);
        if (strict_finite && range) [[unlikely]] {
            CheckFiniteUniforms(gs_setup, "GS uniform", range->first_index, range->count,
                                cmd_list.addr + 4 * cmd_list.current_index);
        }
        break;
    }
    case PICA_REG_INDEX(gs.program.set_word[0]):
    case PICA_REG_INDEX(gs.program.set_word[1]):
    case PICA_REG_INDEX(gs.program.set_word[2]):
    case PICA_REG_INDEX(gs.program.set_word[3]):
    case PICA_REG_INDEX(gs.program.set_word[4]):
    case PICA_REG_INDEX(gs.program.set_word[5]):
    case PICA_REG_INDEX(gs.program.set_word[6]):
    case PICA_REG_INDEX(gs.program.set_word[7]): {
        u32& offset = regs.internal.gs.program.offset;
        if (offset + count > 4096) {
            LOG_ERROR(HW_GPU, "Invalid GS program offset {} count {}", offset, count);
        } else {
            gs_setup.UpdateProgramCodeRange(offset, values, count);
            offset += count;
        }
        break;
    }
    case PICA_REG_INDEX(gs.swizzle_patterns.set_word[0]):
    case PICA_REG_INDEX(gs.swizzle_patterns.set_word[1]):
    case PICA_REG_INDEX(gs.swizzle_patterns.set_word[2]):
    case PICA_REG_INDEX(gs.swizzle_patterns.set_word[3]):
    case PICA_REG_INDEX(gs.swizzle_patterns.set_word[4]):
    case PICA_REG_INDEX(gs.swizzle_patterns.set_word[5]):
    case PICA_REG_INDEX(gs.swizzle_patterns.set_word[6]):
    case PICA_REG_INDEX(gs.swizzle_patterns.set_word[7]): {
        u32& offset = regs.internal.gs.swizzle_patterns.offset;
        if (offset + count > gs_setup.GetSwizzleData().size()) {
            LOG_ERROR(HW_GPU, "Invalid GS swizzle pattern offset {} count {}", offset, count);
        } else {
            gs_setup.UpdateSwizzleDataRange(offset, values, count);
            offset += count;
        }
        break;
    }
    case PICA_REG_INDEX(vs.uniform_setup.set_value[0]):
    case PICA_REG_INDEX(vs.uniform_setup.set_value[1]):
    case PICA_REG_INDEX(vs.uniform_setup.set_value[2]):
    case PICA_REG_INDEX(vs.uniform_setup.set_value[3]):
    case PICA_REG_INDEX(vs.uniform_setup.set_value[4]):
    case PICA_REG_INDEX(vs.uniform_setup.set_value[5]):
    case PICA_REG_INDEX(vs.uniform_setup.set_value[6]):
    case PICA_REG_INDEX(vs.uniform_setup.set_value[7]): {
        const auto range = vs_setup.WriteUniformFloatRegRange(regs.internal.vs, values, count);
        if (strict_finite && range) [[unlikely]] {
            CheckFiniteUniforms(vs_setup, "VS uniform", range->first_index, range->count,
                                cmd_list.addr + 4 * cmd_list.current_index);
        }
        if (range && !regs.internal.pipeline.gs_unit_exclusive_configuration &&
            regs.internal.pipeline.use_gs == PipelineRegs::UseGS::No) {
            for (u32 i = 0; i < range->count; ++i) {
                const u32 idx = range->first_index + i;
                gs_setup.uniforms.f[idx] = vs_setup.uniforms.f[idx];
            }
        }
        break;
    }
    case PICA_REG_INDEX(vs.program.set_word[0]):
    case PICA_REG_INDEX(vs.program.set_word[1]):
    case PICA_REG_INDEX(vs.program.set_word[2]):
    case PICA_REG_INDEX(vs.program.set_word[3]):
    case PICA_REG_INDEX(vs.program.set_word[4]):
    case PICA_REG_INDEX(vs.program.set_word[5]):
    case PICA_REG_INDEX(vs.program.set_word[6]):
    case PICA_REG_INDEX(vs.program.set_word[7]): {
        u32& offset = regs.internal.vs.program.offset;
        if (offset + count > 512) {
            LOG_ERROR(HW_GPU, "Invalid VS program offset {} count {}", offset, count);
        } else {
            vs_setup.UpdateProgramCodeRange(offset, values, count);
            if (!regs.internal.pipeline.gs_unit_exclusive_configuration &&
                regs.internal.pipeline.use_gs == PipelineRegs::UseGS::No) {
                gs_setup.UpdateProgramCodeRange(offset, values, count);
            }
            offset += count;
        }
        break;
    }
    case PICA_REG_INDEX(vs.swizzle_patterns.set_word[0]):
    case PICA_REG_INDEX(vs.swizzle_patterns.set_word[1]):
    case PICA_REG_INDEX(vs.swizzle_patterns.set_word[2]):
    case PICA_REG_INDEX(vs.swizzle_patterns.set_word[3]):
    case PICA_REG_INDEX(vs.swizzle_patterns.set_word[4]):
    case PICA_REG_INDEX(vs.swizzle_patterns.set_word[5]):
    case PICA_REG_INDEX(vs.swizzle_patterns.set_word[6]):
    case PICA_REG_INDEX(vs.swizzle_patterns.set_word[7]): {
        u32& offset = regs.internal.vs.swizzle_patterns.offset;
        if (offset + count > vs_setup.GetSwizzleData().size()) {
            LOG_ERROR(HW_GPU, "Invalid VS swizzle pattern offset {} count {}", offset, count);
        } else {
            vs_setup.UpdateSwizzleDataRange(offset, values, count);
            if (!regs.internal.pipeline.gs_unit_exclusive_configuration &&
                regs.internal.pipeline.use_gs == PipelineRegs::UseGS::No) {
                gs_setup.UpdateSwizzleDataRange(offset, values, count);
            }
            offset += count;
        }
        break;
    }
    case PICA_REG_INDEX(lighting.lut_data[0]):
    case PICA_REG_INDEX(lighting.lut_data[1]):
    case PICA_REG_INDEX(lighting.lut_data[2]):
    case PICA_REG_INDEX(lighting.lut_data[3]):
    case PICA_REG_INDEX(lighting.lut_data[4]):
    case PICA_REG_INDEX(lighting.lut_data[5]):
    case PICA_REG_INDEX(lighting.lut_data[6]):
    case PICA_REG_INDEX(lighting.lut_data[7]): {
        auto& lut_config = regs.internal.lighting.lut_config;

        for (u32 i = 0; i < count; i++) {
            const u32 prev =
                std::exchange(lighting
                                  .luts[lut_config.type][(lut_config.index + i) %
                                                         lighting.luts[lut_config.type].size()]
                                  .raw,
                              values[i]);
            lighting.lut_dirty |= (prev != values[i]) << lut_config.type;
        }
        lut_config.index.Assign(lut_config.index + count);
        break;
    }
    case PICA_REG_INDEX(texturing.fog_lut_data[0]):
    case PICA_REG_INDEX(texturing.fog_lut_data[1]):
    case PICA_REG_INDEX(texturing.fog_lut_data[2]):
    case PICA_REG_INDEX(texturing.fog_lut_data[3]):
    case PICA_REG_INDEX(texturing.fog_lut_data[4]):
    case PICA_REG_INDEX(texturing.fog_lut_data[5]):
    case PICA_REG_INDEX(texturing.fog_lut_data[6]):
    case PICA_REG_INDEX(texturing.fog_lut_data[7]): {
        for (u32 i = 0; i < count; i++) {
            const u32 prev = std::exchange(
                fog.lut[(regs.internal.texturing.fog_lut_offset + i) % 128].raw, values[i]);
            fog.lut_dirty |= prev != values[i];
        }
        regs.internal.texturing.fog_lut_offset.Assign(regs.internal.texturing.fog_lut_offset +
                                                      count);
        break;
    }
    case PICA_REG_INDEX(framebuffer.gas.lut_data):
        for (u32 i = 0; i < count; i++) {
            WriteGasLut(values[i]);
        }
        break;
    case PICA_REG_INDEX(texturing.proctex_lut_data[0]):
    case PICA_REG_INDEX(texturing.proctex_lut_data[1]):
    case PICA_REG_INDEX(texturing.proctex_lut_data[2]):
    case PICA_REG_INDEX(texturing.proctex_lut_data[3]):
    case PICA_REG_INDEX(texturing.proctex_lut_data[4]):
    case PICA_REG_INDEX(texturing.proctex_lut_data[5]):
    case PICA_REG_INDEX(texturing.proctex_lut_data[6]):
    case PICA_REG_INDEX(texturing.proctex_lut_data[7]): {
        auto& index = regs.internal.texturing.proctex_lut_config.index;
        const auto lut_table = regs.internal.texturing.proctex_lut_config.ref_table.Value();

        for (u32 i = 0; i < count; i++) {

            const auto sync_lut = [&](auto& proctex_table) {
                const u32 prev =
                    std::exchange(proctex_table[(index + i) % proctex_table.size()].raw, values[i]);
                proctex.table_dirty |= (prev != values[i]) << u32(lut_table);
            };

            switch (lut_table) {
            case TexturingRegs::ProcTexLutTable::Noise:
                sync_lut(proctex.noise_table);
                break;
            case TexturingRegs::ProcTexLutTable::ColorMap:
                sync_lut(proctex.color_map_table);
                break;
            case TexturingRegs::ProcTexLutTable::AlphaMap:
                sync_lut(proctex.alpha_map_table);
                break;
            case TexturingRegs::ProcTexLutTable::Color:
                sync_lut(proctex.color_table);
                break;
            case TexturingRegs::ProcTexLutTable::ColorDiff:
                sync_lut(proctex.color_diff_table);
                break;
            }
        }
        index.Assign(index + count);
        break;
    }
    }
}

// Handle special registers. This function should also include the
// registers that support batch processing can be submitted
// individually.
void PicaCore::HandleSpecialReg(u32 id, u32 value, bool& stop_requested) {
    switch (id) {
    // Trigger IRQ
    case PICA_REG_INDEX(irq_request):
        // TODO(PabloMK7): This logic is not fully accurate, but close enough:
        // https://problemkaputt.de/gbatek-3ds-gpu-internal-registers-finalize-interrupt-registers.htm
        if (any_byte_match(regs.internal.reg_array[id], regs.internal.irq_compare)) [[likely]] {
            signal_interrupt(Service::GSP::InterruptId::P3D,
                             delay_generator.CalculateAndResetDelay());
            if (regs.internal.irq_autostop) [[likely]] {
                stop_requested = true;
            }
        }
        break;

    case PICA_REG_INDEX(pipeline.triangle_topology):
        primitive_assembler.Reconfigure(regs.internal.pipeline.triangle_topology);
        break;

    case PICA_REG_INDEX(pipeline.restart_primitive):
        primitive_assembler.Reset();
        break;

    case PICA_REG_INDEX(pipeline.vs_default_attributes_setup.index):
        immediate.Reset();
        break;

    // Load default vertex input attributes
    case PICA_REG_INDEX(pipeline.vs_default_attributes_setup.set_value[0]):
    case PICA_REG_INDEX(pipeline.vs_default_attributes_setup.set_value[1]):
    case PICA_REG_INDEX(pipeline.vs_default_attributes_setup.set_value[2]):
        SubmitImmediate(value);
        break;

    case PICA_REG_INDEX(pipeline.gpu_mode):
        // This register likely just enables vertex processing and doesn't need any special handling
        break;

    case PICA_REG_INDEX(pipeline.command_buffer.trigger[0]):
    case PICA_REG_INDEX(pipeline.command_buffer.trigger[1]): {
        const u32 index = static_cast<u32>(id - PICA_REG_INDEX(pipeline.command_buffer.trigger[0]));
        const PAddr addr = regs.internal.pipeline.command_buffer.GetPhysicalAddress(index);
        const u32 size = regs.internal.pipeline.command_buffer.GetSize(index);
        const u8* head = memory.GetPhysicalPointer(addr);
        if (strict_cmdlist) [[unlikely]] {
            CheckCommandSegment(memory, addr, size, head);
        }
        if (Memory::strict_cache_enabled) [[unlikely]] {
            memory.DiagnoseDeviceRead(addr, size, "PICA chained commands", addr);
        }
        cmd_list.Reset(addr, head, size);
        break;
    }

    // It seems like these trigger vertex rendering
    case PICA_REG_INDEX(pipeline.trigger_draw):
    case PICA_REG_INDEX(pipeline.trigger_draw_indexed): {
        const bool is_indexed = (id == PICA_REG_INDEX(pipeline.trigger_draw_indexed));
        if (track_drawn_targets && TrackRightEyeDraw()) [[unlikely]] {
            break;
        }
        TextureTrace::Draw(memory, regs.internal.texturing, regs.internal.pipeline.num_vertices);
        DrawArrays(is_indexed);
        break;
    }

    case PICA_REG_INDEX(gs.bool_uniforms):
        gs_setup.WriteUniformBoolReg(regs.internal.gs.bool_uniforms.Value());
        break;

    case PICA_REG_INDEX(gs.int_uniforms[0]):
    case PICA_REG_INDEX(gs.int_uniforms[1]):
    case PICA_REG_INDEX(gs.int_uniforms[2]):
    case PICA_REG_INDEX(gs.int_uniforms[3]): {
        const u32 index = (id - PICA_REG_INDEX(gs.int_uniforms[0]));
        gs_setup.WriteUniformIntReg(index, regs.internal.gs.GetIntUniform(index));
        break;
    }

    case PICA_REG_INDEX(gs.uniform_setup.set_value[0]):
    case PICA_REG_INDEX(gs.uniform_setup.set_value[1]):
    case PICA_REG_INDEX(gs.uniform_setup.set_value[2]):
    case PICA_REG_INDEX(gs.uniform_setup.set_value[3]):
    case PICA_REG_INDEX(gs.uniform_setup.set_value[4]):
    case PICA_REG_INDEX(gs.uniform_setup.set_value[5]):
    case PICA_REG_INDEX(gs.uniform_setup.set_value[6]):
    case PICA_REG_INDEX(gs.uniform_setup.set_value[7]): {
        const auto index = gs_setup.WriteUniformFloatReg(regs.internal.gs, value);
        if (strict_finite && index) [[unlikely]] {
            CheckFiniteUniforms(gs_setup, "GS uniform", *index, 1,
                                cmd_list.addr + 4 * cmd_list.current_index);
        }
        break;
    }

    case PICA_REG_INDEX(gs.program.set_word[0]):
    case PICA_REG_INDEX(gs.program.set_word[1]):
    case PICA_REG_INDEX(gs.program.set_word[2]):
    case PICA_REG_INDEX(gs.program.set_word[3]):
    case PICA_REG_INDEX(gs.program.set_word[4]):
    case PICA_REG_INDEX(gs.program.set_word[5]):
    case PICA_REG_INDEX(gs.program.set_word[6]):
    case PICA_REG_INDEX(gs.program.set_word[7]): {
        u32& offset = regs.internal.gs.program.offset;
        if (offset >= 4096) {
            LOG_ERROR(HW_GPU, "Invalid GS program offset {}", offset);
        } else {
            gs_setup.UpdateProgramCode(offset, value);
            offset++;
        }
        break;
    }

    case PICA_REG_INDEX(gs.swizzle_patterns.set_word[0]):
    case PICA_REG_INDEX(gs.swizzle_patterns.set_word[1]):
    case PICA_REG_INDEX(gs.swizzle_patterns.set_word[2]):
    case PICA_REG_INDEX(gs.swizzle_patterns.set_word[3]):
    case PICA_REG_INDEX(gs.swizzle_patterns.set_word[4]):
    case PICA_REG_INDEX(gs.swizzle_patterns.set_word[5]):
    case PICA_REG_INDEX(gs.swizzle_patterns.set_word[6]):
    case PICA_REG_INDEX(gs.swizzle_patterns.set_word[7]): {
        u32& offset = regs.internal.gs.swizzle_patterns.offset;
        if (offset >= gs_setup.GetSwizzleData().size()) {
            LOG_ERROR(HW_GPU, "Invalid GS swizzle pattern offset {}", offset);
        } else {
            gs_setup.UpdateSwizzleData(offset, value);
            offset++;
        }
        break;
    }

    case PICA_REG_INDEX(vs.output_mask):
        if (!regs.internal.pipeline.gs_unit_exclusive_configuration &&
            regs.internal.pipeline.use_gs == PipelineRegs::UseGS::No) {
            regs.internal.gs.output_mask.Assign(value);
        }
        break;

    case PICA_REG_INDEX(vs.bool_uniforms):
        vs_setup.WriteUniformBoolReg(regs.internal.vs.bool_uniforms.Value());
        if (!regs.internal.pipeline.gs_unit_exclusive_configuration &&
            regs.internal.pipeline.use_gs == PipelineRegs::UseGS::No) {
            gs_setup.WriteUniformBoolReg(regs.internal.vs.bool_uniforms.Value());
        }
        break;

    case PICA_REG_INDEX(vs.int_uniforms[0]):
    case PICA_REG_INDEX(vs.int_uniforms[1]):
    case PICA_REG_INDEX(vs.int_uniforms[2]):
    case PICA_REG_INDEX(vs.int_uniforms[3]): {
        const u32 index = (id - PICA_REG_INDEX(vs.int_uniforms[0]));
        vs_setup.WriteUniformIntReg(index, regs.internal.vs.GetIntUniform(index));
        if (!regs.internal.pipeline.gs_unit_exclusive_configuration &&
            regs.internal.pipeline.use_gs == PipelineRegs::UseGS::No) {
            gs_setup.WriteUniformIntReg(index, regs.internal.vs.GetIntUniform(index));
        }
        break;
    }

    case PICA_REG_INDEX(vs.uniform_setup.set_value[0]):
    case PICA_REG_INDEX(vs.uniform_setup.set_value[1]):
    case PICA_REG_INDEX(vs.uniform_setup.set_value[2]):
    case PICA_REG_INDEX(vs.uniform_setup.set_value[3]):
    case PICA_REG_INDEX(vs.uniform_setup.set_value[4]):
    case PICA_REG_INDEX(vs.uniform_setup.set_value[5]):
    case PICA_REG_INDEX(vs.uniform_setup.set_value[6]):
    case PICA_REG_INDEX(vs.uniform_setup.set_value[7]): {
        const auto index = vs_setup.WriteUniformFloatReg(regs.internal.vs, value);
        if (strict_finite && index) [[unlikely]] {
            CheckFiniteUniforms(vs_setup, "VS uniform", *index, 1,
                                cmd_list.addr + 4 * cmd_list.current_index);
        }
        if (!regs.internal.pipeline.gs_unit_exclusive_configuration &&
            regs.internal.pipeline.use_gs == PipelineRegs::UseGS::No && index) {
            gs_setup.uniforms.f[index.value()] = vs_setup.uniforms.f[index.value()];
        }
        break;
    }

    case PICA_REG_INDEX(vs.program.set_word[0]):
    case PICA_REG_INDEX(vs.program.set_word[1]):
    case PICA_REG_INDEX(vs.program.set_word[2]):
    case PICA_REG_INDEX(vs.program.set_word[3]):
    case PICA_REG_INDEX(vs.program.set_word[4]):
    case PICA_REG_INDEX(vs.program.set_word[5]):
    case PICA_REG_INDEX(vs.program.set_word[6]):
    case PICA_REG_INDEX(vs.program.set_word[7]): {
        u32& offset = regs.internal.vs.program.offset;
        if (offset >= 512) {
            LOG_ERROR(HW_GPU, "Invalid VS program offset {}", offset);
        } else {
            vs_setup.UpdateProgramCode(offset, value);
            if (!regs.internal.pipeline.gs_unit_exclusive_configuration &&
                regs.internal.pipeline.use_gs == PipelineRegs::UseGS::No) {
                gs_setup.UpdateProgramCode(offset, value);
            }
            offset++;
        }
        break;
    }

    case PICA_REG_INDEX(vs.swizzle_patterns.set_word[0]):
    case PICA_REG_INDEX(vs.swizzle_patterns.set_word[1]):
    case PICA_REG_INDEX(vs.swizzle_patterns.set_word[2]):
    case PICA_REG_INDEX(vs.swizzle_patterns.set_word[3]):
    case PICA_REG_INDEX(vs.swizzle_patterns.set_word[4]):
    case PICA_REG_INDEX(vs.swizzle_patterns.set_word[5]):
    case PICA_REG_INDEX(vs.swizzle_patterns.set_word[6]):
    case PICA_REG_INDEX(vs.swizzle_patterns.set_word[7]): {
        u32& offset = regs.internal.vs.swizzle_patterns.offset;
        if (offset >= vs_setup.GetSwizzleData().size()) {
            LOG_ERROR(HW_GPU, "Invalid VS swizzle pattern offset {}", offset);
        } else {
            vs_setup.UpdateSwizzleData(offset, value);
            if (!regs.internal.pipeline.gs_unit_exclusive_configuration &&
                regs.internal.pipeline.use_gs == PipelineRegs::UseGS::No) {
                gs_setup.UpdateSwizzleData(offset, value);
            }
            offset++;
        }
        break;
    }

    case PICA_REG_INDEX(lighting.lut_data[0]):
    case PICA_REG_INDEX(lighting.lut_data[1]):
    case PICA_REG_INDEX(lighting.lut_data[2]):
    case PICA_REG_INDEX(lighting.lut_data[3]):
    case PICA_REG_INDEX(lighting.lut_data[4]):
    case PICA_REG_INDEX(lighting.lut_data[5]):
    case PICA_REG_INDEX(lighting.lut_data[6]):
    case PICA_REG_INDEX(lighting.lut_data[7]): {
        auto& lut_config = regs.internal.lighting.lut_config;

        const u32 prev = std::exchange(lighting.luts[lut_config.type][lut_config.index].raw, value);
        lighting.lut_dirty |= (prev != value) << lut_config.type;
        lut_config.index.Assign(lut_config.index + 1);
        break;
    }

    case PICA_REG_INDEX(texturing.fog_lut_data[0]):
    case PICA_REG_INDEX(texturing.fog_lut_data[1]):
    case PICA_REG_INDEX(texturing.fog_lut_data[2]):
    case PICA_REG_INDEX(texturing.fog_lut_data[3]):
    case PICA_REG_INDEX(texturing.fog_lut_data[4]):
    case PICA_REG_INDEX(texturing.fog_lut_data[5]):
    case PICA_REG_INDEX(texturing.fog_lut_data[6]):
    case PICA_REG_INDEX(texturing.fog_lut_data[7]): {
        const u32 prev =
            std::exchange(fog.lut[regs.internal.texturing.fog_lut_offset % 128].raw, value);
        fog.lut_dirty |= prev != value;
        regs.internal.texturing.fog_lut_offset.Assign(regs.internal.texturing.fog_lut_offset + 1);
        break;
    }

    case PICA_REG_INDEX(framebuffer.gas.lut_data):
        WriteGasLut(value);
        break;

    case PICA_REG_INDEX(framebuffer.gas.acc_max_feedback):
        SetGasAccMaxFeedback(gas.acc_max_feedback);
        gas.acc_max_reset = true;
        break;

    case PICA_REG_INDEX(texturing.gas_acc_max):
        gas.acc_max_from_feedback = false;
        break;

    case PICA_REG_INDEX(texturing.proctex_lut_data[0]):
    case PICA_REG_INDEX(texturing.proctex_lut_data[1]):
    case PICA_REG_INDEX(texturing.proctex_lut_data[2]):
    case PICA_REG_INDEX(texturing.proctex_lut_data[3]):
    case PICA_REG_INDEX(texturing.proctex_lut_data[4]):
    case PICA_REG_INDEX(texturing.proctex_lut_data[5]):
    case PICA_REG_INDEX(texturing.proctex_lut_data[6]):
    case PICA_REG_INDEX(texturing.proctex_lut_data[7]): {
        auto& index = regs.internal.texturing.proctex_lut_config.index;
        const auto lut_table = regs.internal.texturing.proctex_lut_config.ref_table.Value();

        const auto sync_lut = [&](auto& proctex_table) {
            const u32 prev = std::exchange(proctex_table[index % proctex_table.size()].raw, value);
            proctex.table_dirty |= (prev != value) << u32(lut_table);
        };

        switch (lut_table) {
        case TexturingRegs::ProcTexLutTable::Noise:
            sync_lut(proctex.noise_table);
            break;
        case TexturingRegs::ProcTexLutTable::ColorMap:
            sync_lut(proctex.color_map_table);
            break;
        case TexturingRegs::ProcTexLutTable::AlphaMap:
            sync_lut(proctex.alpha_map_table);
            break;
        case TexturingRegs::ProcTexLutTable::Color:
            sync_lut(proctex.color_table);
            break;
        case TexturingRegs::ProcTexLutTable::ColorDiff:
            sync_lut(proctex.color_diff_table);
            break;
        }
        index.Assign(index + 1);
        break;
    }
    default:
        break;
    }
}

// Handle batch register writes
void PicaCore::WriteInternalRegBatch(u32 id, const u32* values, u32 count, u32 mask,
                                     bool& stop_requested) {
    if (id >= RegsInternal::NUM_REGS) [[unlikely]] {
        // Writes to OOB registers are no-op.
        LOG_DEBUG(HW_GPU,
                  "Commandlist tried to write to invalid register 0x{:03X} repeated 0x{:04X} times"
                  "(mask: {:X})",
                  id, count, mask);
        return;
    }

    delay_generator.AddCommands(count);
    const u32 write_mask = ExpandBitsToBytes[mask];
    // Only write the last value to the register array.
    // Batch handlers should take this in mind.
    regs.internal.reg_array[id] =
        (regs.internal.reg_array[id] & ~write_mask) | (values[count - 1] & write_mask);
    dirty_regs.Set(id);

    if (reg_impl_flags_lut[id].SupportsBatch()) {
        // If the register supports batch then call the handler.
        HandleSpecialRegBatch(id, values, count);
    } else if (reg_impl_flags_lut[id].NeedsSpecialHandling()) [[unlikely]] {
        // Unlikely as all special regs that make sense to use batch mode already
        // support batch handling.
        for (u32 i = 0; i < count && !stop_requested; ++i) {
            HandleSpecialReg(id, values[i], stop_requested);
        }
    }
}

// Handle sequential register writes.
void PicaCore::WriteInternalRegSequential(u32 id, const u32* __restrict values, u32 count, u32 mask,
                                          bool& stop_requested) {
    if (id + count > RegsInternal::NUM_REGS) [[unlikely]] {
        // Writes to OOB registers are no-op.
        LOG_DEBUG(
            HW_GPU,
            "Commandlist tried to write to invalid register range 0x{:03X}-0x{:03X} (mask: {:X})",
            id, id + count, mask);
        if (id >= RegsInternal::NUM_REGS) {
            return;
        } else {
            count = RegsInternal::NUM_REGS - id;
        }
    }
    const u32 write_mask = ExpandBitsToBytes[mask];
    u32* __restrict dst = &regs.internal.reg_array[id];
    u32 offset = 0;

    // This code is structured so that it uses the LUT to get the distance from the
    // register ID to the next special register. Then copies the range of normal registers
    // until it reaches the special register which is handled individually, and so on.
    while (offset < count) {
        if (stop_requested) [[unlikely]] {
            break;
        }
        const u32 reg = id + offset;
        // Distance to the next special register, capped by how many writes
        // are actually left in this write. If this register is special this is 0.
        const u32 batch_count =
            std::min<u32>(reg_impl_flags_lut[reg].RegsUntilSpecial(), count - offset);
        if (batch_count > 0) {
            delay_generator.AddCommands(batch_count);

            // Allows the compiler to auto-vectorize thanks to the __restrict keywords.
            // Verified in MSVC that vectorization is happening.
            u32* __restrict batch_dst = dst + offset;
            const u32* __restrict batch_src = values + offset;
            for (u32 i = 0; i < batch_count; ++i) {
                batch_dst[i] = (batch_dst[i] & ~write_mask) | (batch_src[i] & write_mask);
            }

            dirty_regs.SetRange(reg, batch_count);
            offset += batch_count;
        }
        // Whatever register stopped the batch (if we didn't reach the end)
        // needs individual handling, then resume batching after it.
        if (offset < count) {
            WriteInternalReg(id + offset, values[offset], mask, stop_requested);
            ++offset;
        }
    }
}

// Handle individual command write.
void PicaCore::WriteInternalReg(u32 id, u32 value, u32 mask, bool& stop_requested) {
    if (id >= RegsInternal::NUM_REGS) [[unlikely]] {
        // Writes to OOB registers are no-op.
        LOG_DEBUG(
            HW_GPU,
            "Commandlist tried to write to invalid register 0x{:03X} (value: {:08X}, mask: {:X})",
            id, value, mask);
        return;
    }

    delay_generator.AddCommands(1);

    // TODO: Figure out how register masking acts on e.g. vs.uniform_setup.set_value
    const u32 old_value = regs.internal.reg_array[id];
    const u32 write_mask = ExpandBitsToBytes[mask];
    regs.internal.reg_array[id] = (old_value & ~write_mask) | (value & write_mask);

    if (debug_context) [[unlikely]] {
        // Track register write.
        DebugUtils::OnPicaRegWrite(id, mask, regs.internal.reg_array[id]);
        // Track events.
        debug_context->OnEvent(DebugContext::Event::PicaCommandLoaded, &id);
    }

    if (reg_impl_flags_lut[id].NeedsSpecialHandling()) {
        HandleSpecialReg(id, value, stop_requested);
    }

    dirty_regs.Set(id);

    if (debug_context) [[unlikely]] {
        debug_context->OnEvent(DebugContext::Event::PicaCommandProcessed, &id);
    }
}

void PicaCore::WriteGasLut(u32 value) {
    // The first 8 entries are the differences, the next 8 the colors
    auto& index = regs.internal.framebuffer.gas.lut_index;
    const u32 entry = index % 16;
    u32& dst = entry < 8 ? gas.color_diff_table[entry].raw : gas.color_table[entry - 8].raw;
    gas.lut_dirty |= std::exchange(dst, value) != value;
    index.Assign(index + 1);
}

void PicaCore::SubmitImmediate(u32 value) {
    // Push to word to the queue. This returns true when a full attribute is formed.
    if (!immediate.queue.Push(value)) {
        return;
    }

    constexpr std::size_t IMMEDIATE_MODE_INDEX = 0xF;

    auto& setup = regs.internal.pipeline.vs_default_attributes_setup;
    if (setup.index > IMMEDIATE_MODE_INDEX) {
        LOG_ERROR(HW_GPU, "Invalid VS default attribute index {}", setup.index);
        return;
    }

    // Retrieve the attribute and place it in the default attribute buffer.
    const auto attribute = immediate.queue.Get();
    if (strict_finite) [[unlikely]] {
        const bool draw = setup.index == IMMEDIATE_MODE_INDEX;
        CheckFiniteVector(attribute, draw ? "immediate input" : "fixed input",
                          draw ? immediate.current_attribute : setup.index,
                          cmd_list.addr + 4 * cmd_list.current_index);
    }
    if (setup.index < IMMEDIATE_MODE_INDEX) {
        input_default_attributes[setup.index] = attribute;
        setup.index++;
        return;
    }

    // When index is 0xF the attribute is used for immediate mode drawing.
    immediate.input_vertex[immediate.current_attribute] = attribute;
    if (immediate.current_attribute < regs.internal.pipeline.max_input_attrib_index) {
        immediate.current_attribute++;
        return;
    }

    // We formed a vertex, flush.
    DrawImmediate();
}

static const bool strict_l4 = Common::StrictDiagnosticEnabled("AZAHAR_STRICT_PICA_L4_VRAM");

static void CheckUnit1L4(const TexturingRegs& regs, PAddr cursor) {
    const PAddr addr = regs.texture1.GetPhysicalAddress();
    if (regs.main_config.texture1_enable && regs.texture1_format == TexturingRegs::TextureFormat::I4 &&
        addr >= Memory::VRAM_PADDR && addr < Memory::VRAM_PADDR_END) {
        LOG_WARNING(HW_GPU, "STRICT_PICA_L4_VRAM unit=1 tex_pa={:#010x} cmd_cursor={:#010x}",
                    addr, cursor);
    }
}

static const bool strict_tex_binding =
    Common::StrictDiagnosticEnabled("AZAHAR_STRICT_PICA_TEX_BINDING");

static void CheckTextureBindings(const TexturingRegs& regs, PAddr cursor) {
    const auto textures = regs.GetTextures();
    for (u32 unit = 0; unit < textures.size(); ++unit) {
        if (textures[unit].enabled && textures[unit].config.address == 0) {
            LOG_WARNING(HW_GPU, "STRICT_PICA_TEX_BINDING unit={} tex_pa=0 cmd_cursor={:#010x}",
                        unit, cursor);
        }
    }
}

static const bool strict_fb_read = Common::StrictDiagnosticEnabled("AZAHAR_STRICT_PICA_FB_READ");

static void CheckFramebufferRead(const FramebufferRegs& regs, PAddr cursor) {
    const auto& fb = regs.framebuffer;
    const auto& om = regs.output_merger;
    // Even COPY with blending off can need the existing color tile on hardware.
    if (!fb.allow_color_read && fb.allow_color_write && (om.depth_color_mask & 0xf00) &&
        !om.alphablend_enable && om.logic_op == FramebufferRegs::LogicOp::Copy) {
        LOG_WARNING(HW_GPU, "STRICT_PICA_FB_READ COPY with color read off fb_pa={:#010x} "
                            "cmd_cursor={:#010x}",
                    fb.GetColorBufferPhysicalAddress(), cursor);
    }
}

static const bool strict_mova = Common::StrictDiagnosticEnabled("AZAHAR_STRICT_PICA_MOVA");

static const bool strict_outmap = Common::StrictDiagnosticEnabled("AZAHAR_STRICT_PICA_OUTMAP");

static void CheckVertexProgram(const ShaderSetup& setup, const ShaderUnit& unit,
                               const RegsInternal& regs, PAddr cursor) {
    const auto trace = Shader::TraceVertex(setup, unit);
    if (strict_mova && trace.consecutive_mova) {
        LOG_WARNING(HW_GPU, "STRICT_PICA_MOVA consecutive MOVA vs_pc={} cmd_cursor={:#010x}",
                    *trace.consecutive_mova, cursor);
    }
    if (!strict_outmap || !trace.end_pc || regs.pipeline.use_gs == PipelineRegs::UseGS::Yes) {
        return;
    }
    const u32 mask = regs.vs.output_mask;
    const u32 total = regs.rasterizer.vs_output_total;
    if (static_cast<u32>(std::popcount(mask)) != total) {
        LOG_WARNING(HW_GPU, "STRICT_PICA_OUTMAP mask={:#06x} total={} cmd_cursor={:#010x}",
                    mask, total, cursor);
    }
    u32 slot = 0;
    for (u32 reg = 0; reg < trace.output_writes.size(); ++reg) {
        const bool mapped = (mask & (1u << reg)) != 0;
        const u32 map = mapped && slot < total &&
                                slot < std::size(regs.rasterizer.vs_output_attributes)
                            ? regs.rasterizer.vs_output_attributes[slot].raw
                            : 0x1f1f1f1f;
        slot += mapped;
        for (u32 lane = 0; lane < 4; ++lane) {
            const bool mapped_lane = ((map >> (8 * lane)) & 31) != 31;
            const u32 writes = trace.output_writes[reg][lane];
            if ((!mapped && writes != 0) || (mapped_lane && writes != 1)) {
                LOG_WARNING(HW_GPU,
                            "STRICT_PICA_OUTMAP o{}.{} writes={} mask={:#06x} mapped_lane={} "
                            "vs_end_pc={} cmd_cursor={:#010x}",
                            reg, lane, writes, mask, mapped_lane, *trace.end_pc, cursor);
            }
        }
    }
}

static void DiagnoseDrawCache(Memory::MemorySystem& memory, const RegsInternal& regs,
                              PAddr cursor) {
    const auto textures = regs.texturing.GetTextures();
    for (u32 unit = 0; unit < textures.size(); ++unit) {
        const auto& [enabled, config, format] = textures[unit];
        if (!enabled || !config.width || !config.height || format > TexturingRegs::TextureFormat::ETC1A4) {
            continue;
        }
        const auto levels = config.lod.max_level.Value();
        u32 size = 0;
        for (u32 level = 0; level <= levels; ++level) {
            const u32 w = std::max(8u, config.width >> level);
            const u32 h = std::max(8u, config.height >> level);
            size += ((w + 7) / 8) * ((h + 7) / 8) *
                    static_cast<u32>(Texture::CalculateTileSize(format));
        }
        using Type = TexturingRegs::TextureConfig::TextureType;
        const bool cube = unit == 0 && (config.type == Type::TextureCube || config.type == Type::ShadowCube);
        for (u32 face = 0; face < (cube ? 6u : 1u); ++face) {
            const PAddr addr = cube ? regs.texturing.GetCubePhysicalAddress(
                                          static_cast<TexturingRegs::CubeFace>(face)) :
                                      config.GetPhysicalAddress();
            memory.DiagnoseDeviceRead(addr, size, "PICA texture", cursor);
        }
    }

    // Declared target envelopes are conservative, especially for clipped or
    // rejected fragments. Normal VRAM targets are outside the FCRAM tracker.
    const auto& fb = regs.framebuffer.framebuffer;
    const auto& om = regs.framebuffer.output_merger;
    const u32 pixels = fb.GetWidth() * fb.GetHeight();
    if (fb.color_format <= FramebufferRegs::ColorFormat::RGBA4) {
        const PAddr addr = fb.GetColorBufferPhysicalAddress();
        const u32 bytes = pixels * FramebufferRegs::BytesPerColorPixel(fb.color_format);
        if (fb.allow_color_read) {
            memory.DiagnoseDeviceRead(addr, bytes, "PICA color target", cursor);
        }
        if (fb.allow_color_write && (om.depth_color_mask & 0xf00)) {
            memory.DiagnoseDeviceWrite(addr, bytes);
        }
    }
    if (fb.depth_format == FramebufferRegs::DepthFormat::D16 ||
        fb.depth_format == FramebufferRegs::DepthFormat::D24 ||
        fb.depth_format == FramebufferRegs::DepthFormat::D24S8) {
        const PAddr addr = fb.GetDepthBufferPhysicalAddress();
        const u32 bytes = pixels * FramebufferRegs::BytesPerDepthPixel(fb.depth_format);
        if (om.depth_test_enable || om.stencil_test.enable) {
            memory.DiagnoseDeviceRead(addr, bytes, "PICA depth target", cursor);
        }
        if (fb.allow_depth_stencil_write && (om.depth_write_enable || om.stencil_test.enable)) {
            memory.DiagnoseDeviceWrite(addr, bytes);
        }
    }
}

void PicaCore::DrawImmediate() {
    if (Memory::strict_cache_enabled) [[unlikely]] {
        DiagnoseDrawCache(memory, regs.internal, cmd_list.addr + 4 * cmd_list.current_index);
    }
    if (strict_fb_read) [[unlikely]] {
        CheckFramebufferRead(regs.internal.framebuffer, cmd_list.addr + 4 * cmd_list.current_index);
    }
    if (strict_tex_binding) [[unlikely]] {
        CheckTextureBindings(regs.internal.texturing, cmd_list.addr + 4 * cmd_list.current_index);
    }
    if (strict_l4) [[unlikely]] {
        CheckUnit1L4(regs.internal.texturing, cmd_list.addr + 4 * cmd_list.current_index);
    }
    // Compile the vertex shader.
    shader_engine->SetupBatch(vs_setup, regs.internal.vs.main_offset);

    // Track vertex in the debug recorder.
    if (debug_context) {
        debug_context->OnEvent(DebugContext::Event::VertexShaderInvocation,
                               std::addressof(immediate.input_vertex));
    }

    ShaderUnit shader_unit;
    AttributeBuffer output{};

    // Invoke the vertex shader for the vertex.
    shader_unit.LoadInput(regs.internal.vs, immediate.input_vertex);
    if (strict_mova || strict_outmap) [[unlikely]] {
        CheckVertexProgram(vs_setup, shader_unit, regs.internal,
                           cmd_list.addr + 4 * cmd_list.current_index);
    }
    shader_engine->Run(vs_setup, shader_unit);
    shader_unit.WriteOutput(regs.internal.vs, output);

    // Reconfigure geometry pipeline if needed.
    if (immediate.reset_geometry_pipeline) {
        geometry_pipeline.Reconfigure();
        immediate.reset_geometry_pipeline = false;
    }

    // Send to geometry pipeline.
    ASSERT(!geometry_pipeline.NeedIndexInput());
    geometry_pipeline.Setup(shader_engine.get());
    output_map = OutputVertexMap(regs.internal.rasterizer);
    geometry_pipeline.SubmitVertex(output);

    // Flush the immediate triangle.
    rasterizer->DrawTriangles();
    immediate.current_attribute = 0;

    if (debug_context) {
        debug_context->OnEvent(DebugContext::Event::FinishedPrimitiveBatch, nullptr);
    }
}

// Match the byte layout used by VertexLoader, including natural alignment and
// the explicit padding selectors documented for GPUREG_ATTRIBBUFFERi_CONFIG1.
static void WarnAboutAttributeStrides(const PipelineRegs& pipeline, PAddr packet_addr,
                                      bool is_indexed) {
    const auto& attributes = pipeline.vertex_attributes;
    for (u32 i = 0; i < 12; ++i) {
        const auto& loader = attributes.attribute_loaders[i];
        const u32 count = loader.component_count;
        // Empty slots do not fetch. A count above 12 cannot be decoded from
        // these registers; don't infer a stride from a partial description.
        if (count == 0 || count > 12) {
            continue;
        }
        u32 described_bytes = 0;
        for (u32 c = 0; c < count; ++c) {
            const u32 selector = loader.GetComponent(c);
            if (selector < 12) {
                described_bytes =
                    Common::AlignUp(described_bytes, attributes.GetElementSizeInBytes(selector));
                described_bytes += attributes.GetStride(selector);
            } else {
                described_bytes = Common::AlignUp(described_bytes, 4) + (selector - 11) * 4;
            }
        }
        if (described_bytes != loader.byte_count.Value()) {
            LOG_WARNING(HW_GPU,
                        "STRICT_PICA_ATTR_STRIDE command_pa={:#010x} loader_pa={:#010x} loader={} "
                        "described={} stride={} components={} indexed={}",
                        packet_addr, attributes.GetPhysicalBaseAddress() + loader.data_offset, i,
                        described_bytes, loader.byte_count.Value(), count, is_indexed);
        }
    }
}

static void DiagnoseVertexCache(Memory::MemorySystem& memory, const PipelineRegs& pipeline,
                                bool indexed, PAddr cursor) {
    const auto& attributes = pipeline.vertex_attributes;
    const PAddr base = attributes.GetPhysicalBaseAddress();
    const u32 count = pipeline.num_vertices;
    u32 first = pipeline.vertex_offset;
    u32 last = first + count - 1;
    if (indexed) {
        const PAddr index_pa = base + pipeline.index_array.offset;
        const u32 width = pipeline.index_array.format ? 2 : 1;
        const u64 bytes = u64{count} * width;
        const auto indices = memory.GetPhysicalRef(index_pa);
        if (bytes > indices.GetSize()) {
            return;
        }
        memory.DiagnoseDeviceRead(index_pa, static_cast<u32>(bytes), "PICA indices", cursor);
        first = std::numeric_limits<u32>::max();
        last = 0;
        const auto data = indices.GetReadBytes<u8>(static_cast<std::size_t>(bytes));
        for (u32 i = 0; i < count; ++i) {
            const u32 j = i * width;
            const u32 id = width == 2 ? data[j] | (u32{data[j + 1]} << 8) : data[j];
            first = std::min(first, id);
            last = std::max(last, id);
        }
    }
    for (const auto& loader : attributes.attribute_loaders) {
        if (!loader.component_count || !loader.byte_count) {
            continue;
        }
        // Include the stride envelope of index holes rather than guessing
        // whether a PICA burst would fetch the skipped bytes.
        const u64 start = u64{base} + loader.data_offset + u64{first} * loader.byte_count;
        const u64 bytes = u64{last - first + 1} * loader.byte_count;
        if (start <= std::numeric_limits<PAddr>::max()) {
            memory.DiagnoseDeviceRead(static_cast<PAddr>(start),
                                      static_cast<u32>(std::min<u64>(bytes, Memory::FCRAM_N3DS_SIZE)),
                                      "PICA vertex envelope", cursor);
        }
    }
}

void PicaCore::DrawArrays(bool is_indexed) {
    MICROPROFILE_SCOPE(GPU_Drawing);

    if (Memory::strict_cache_enabled && regs.internal.pipeline.num_vertices != 0) [[unlikely]] {
        const PAddr cursor = cmd_list.addr + 4 * cmd_list.current_index;
        DiagnoseVertexCache(memory, regs.internal.pipeline, is_indexed, cursor);
        DiagnoseDrawCache(memory, regs.internal, cursor);
    }

    static const bool strict_attr_stride =
        Common::StrictDiagnosticEnabled("AZAHAR_STRICT_PICA_ATTR_STRIDE");
    if (strict_attr_stride && regs.internal.pipeline.num_vertices != 0) {
        WarnAboutAttributeStrides(regs.internal.pipeline, cmd_list.addr + 4 * cmd_list.current_index,
                                  is_indexed);
    }

    if (strict_fb_read && regs.internal.pipeline.num_vertices != 0) [[unlikely]] {
        CheckFramebufferRead(regs.internal.framebuffer, cmd_list.addr + 4 * cmd_list.current_index);
    }
    if (strict_tex_binding && regs.internal.pipeline.num_vertices != 0) [[unlikely]] {
        CheckTextureBindings(regs.internal.texturing, cmd_list.addr + 4 * cmd_list.current_index);
    }
    if (strict_l4 && regs.internal.pipeline.num_vertices != 0) [[unlikely]] {
        CheckUnit1L4(regs.internal.texturing, cmd_list.addr + 4 * cmd_list.current_index);
    }

    // Track vertex in the debug recorder.
    if (debug_context) {
        debug_context->OnEvent(DebugContext::Event::IncomingPrimitiveBatch, nullptr);
    }

    const bool accelerate_draw = [this] {
        // Inspect shader output only when the viewport can reach the limit. The
        // resulting triangles can still use the selected hardware rasterizer.
        if (StrictExtent::Enabled() && ExtentViewport(regs.internal.rasterizer).MayReachLimit()) {
            return false;
        }
        // Geometry shaders cannot be accelerated due to register preservation.
        if (regs.internal.pipeline.use_gs == PipelineRegs::UseGS::Yes) {
            return false;
        }

        // TODO (wwylele): for Strip/Fan topology, if the primitive assember is not restarted
        // after this draw call, the buffered vertex from this draw should "leak" to the next
        // draw, in which case we should buffer the vertex into the software primitive assember,
        // or disable accelerate draw completely. However, there is not game found yet that does
        // this, so this is left unimplemented for now. Revisit this when an issue is found in
        // games.

        bool accelerate_draw = Settings::values.use_hw_shader && primitive_assembler.IsEmpty();
        const auto topology = primitive_assembler.GetTopology();
        if (topology == PipelineRegs::TriangleTopology::Shader ||
            topology == PipelineRegs::TriangleTopology::List) {
            accelerate_draw = accelerate_draw && (regs.internal.pipeline.num_vertices % 3) == 0;
        }
        return accelerate_draw;
    }();

    // Add vertices to the delay generator.
    delay_generator.AddVertices(regs.internal.pipeline.num_vertices,
                                regs.internal.pipeline.triangle_topology);

    // Attempt to use hardware vertex shaders if possible.
    if (accelerate_draw && !strict_finite && !strict_mova && !strict_outmap &&
        rasterizer->AccelerateDrawBatch(is_indexed)) {
        return;
    }

    // We cannot accelerate the draw, so load and execute the vertex shader for each vertex.
    LoadVertices(is_indexed);

    // Draw emitted triangles.
    rasterizer->DrawTriangles();

    if (debug_context) {
        debug_context->OnEvent(DebugContext::Event::FinishedPrimitiveBatch, nullptr);
    }
}

void PicaCore::LoadVertices(bool is_indexed) {
    // Read and validate vertex information from the loaders
    const auto& pipeline = regs.internal.pipeline;
    const PAddr base_address = pipeline.vertex_attributes.GetPhysicalBaseAddress();
    auto loader = VertexLoader(memory, pipeline);
    regs.internal.rasterizer.ValidateSemantics();
    output_map = OutputVertexMap(regs.internal.rasterizer);

    // Locate index buffer.
    const auto& index_info = pipeline.index_array;
    const u8* index_address_8 = memory.GetPhysicalPointer(base_address + index_info.offset);
    if (index_address_8 == nullptr) {
        // Mario & Luigi: Superstar Saga sets an invalid base address
        // for the vertex attributes. Return early if that is the case.
        return;
    }
    const u16* index_address_16 = reinterpret_cast<const u16*>(index_address_8);
    const bool index_u16 = index_info.format != 0;

    // Compile the vertex shader for this batch.
    shader_engine->SetupBatch(vs_setup, regs.internal.vs.main_offset);

    // Setup geometry pipeline in case we are using a geometry shader.
    geometry_pipeline.Reconfigure();
    geometry_pipeline.Setup(shader_engine.get());
    ASSERT(!geometry_pipeline.NeedIndexInput() || is_indexed);

    // The batched path adds triangles without the per-vertex handler, so checks that need it opt out.
    if (pipeline.use_gs == PipelineRegs::UseGS::No && !debug_context && !strict_finite &&
        !strict_mova && !strict_outmap && !StrictExtent::Enabled()) {
        LoadVerticesBatched(loader, base_address, index_address_8, index_u16, is_indexed);
        return;
    }

    // Simple circular-replacement vertex cache
    std::array<bool, VERTEX_CACHE_SIZE> vertex_cache_valid{};
    std::array<u16, VERTEX_CACHE_SIZE> vertex_cache_ids;
    std::array<AttributeBuffer, VERTEX_CACHE_SIZE> vertex_cache;
    u32 vertex_cache_pos = 0;

    ShaderUnit shader_unit;
    AttributeBuffer vs_output;

    for (u32 index = 0; index < pipeline.num_vertices; ++index) {
        // Indexed rendering doesn't use the start offset
        const u32 vertex = is_indexed
                               ? (index_u16 ? index_address_16[index] : index_address_8[index])
                               : (index + pipeline.vertex_offset);

        bool vertex_cache_hit = false;
        if (is_indexed) {
            if (geometry_pipeline.NeedIndexInput()) {
                geometry_pipeline.SubmitIndex(vertex);
                continue;
            }

            for (u32 i = 0; i < VERTEX_CACHE_SIZE; ++i) {
                if (vertex_cache_valid[i] && vertex == vertex_cache_ids[i]) {
                    vs_output = vertex_cache[i];
                    vertex_cache_hit = true;
                    break;
                }
            }
        }

        if (!vertex_cache_hit) {
            // Initialize data for the current vertex
            AttributeBuffer input;
            if (strict_finite || strict_mova || strict_outmap) [[unlikely]] {
                input = {};
            }
            loader.LoadVertex(base_address, index, vertex, input, input_default_attributes);
            if (strict_finite) [[unlikely]] {
                for (u32 attr = 0; attr <= regs.internal.vs.max_input_attribute_index; ++attr) {
                    CheckFiniteVector(input[attr], "array input", attr,
                                      cmd_list.addr + 4 * cmd_list.current_index);
                }
            }

            // Record vertex processing to the debugger.
            if (debug_context) {
                debug_context->OnEvent(DebugContext::Event::VertexShaderInvocation,
                                       std::addressof(input));
            }

            // Invoke the vertex shader for this vertex.
            shader_unit.LoadInput(regs.internal.vs, input);
            if (strict_mova || strict_outmap) [[unlikely]] {
                CheckVertexProgram(vs_setup, shader_unit, regs.internal,
                                   cmd_list.addr + 4 * cmd_list.current_index);
            }
            shader_engine->Run(vs_setup, shader_unit);
            shader_unit.WriteOutput(regs.internal.vs, vs_output);

            // Cache the vertex when doing indexed rendering.
            if (is_indexed) {
                vertex_cache[vertex_cache_pos] = vs_output;
                vertex_cache_valid[vertex_cache_pos] = true;
                vertex_cache_ids[vertex_cache_pos] = vertex;
                vertex_cache_pos = (vertex_cache_pos + 1) % VERTEX_CACHE_SIZE;
            }
        }

        // Send to geometry pipeline
        geometry_pipeline.SubmitVertex(vs_output);
    }
}

void PicaCore::LoadVerticesBatched(VertexLoader& loader, PAddr base_address,
                                   const u8* index_address_8, bool index_u16, bool is_indexed) {
    const auto& pipeline = regs.internal.pipeline;
    const auto& vs = regs.internal.vs;
    const u16* index_address_16 = reinterpret_cast<const u16*>(index_address_8);
    const auto get_vertex = [&](u32 index) -> u32 {
        // Indexed rendering doesn't use the start offset
        return is_indexed ? (index_u16 ? index_address_16[index] : index_address_8[index])
                          : (index + pipeline.vertex_offset);
    };

    vertex_batch.inputs.resize(CHUNK_SIZE);
    vertex_batch.outputs.resize(CHUNK_SIZE);
    vertex_batch.vertices.resize(VERTEX_RING_SIZE);
    vertex_batch.refs.resize(CHUNK_SIZE);
    if (is_indexed) {
        vertex_batch.last_miss.resize(1 << 16);
        if (++vertex_batch.draw_serial == 0) {
            std::fill(vertex_batch.last_miss.begin(), vertex_batch.last_miss.end(), 0);
            vertex_batch.draw_serial = 1;
        }
    }

    if (pipeline.num_vertices == 0) {
        return;
    }
    u32 vertex_min = get_vertex(0);
    u32 vertex_max = vertex_min;
    if (is_indexed) {
        for (u32 index = 1; index < pipeline.num_vertices; ++index) {
            const u32 vertex = get_vertex(index);
            vertex_min = std::min(vertex_min, vertex);
            vertex_max = std::max(vertex_max, vertex);
        }
    } else {
        vertex_max = get_vertex(pipeline.num_vertices - 1);
    }
    // Without host pointers for the whole draw, every attribute is looked up for every vertex
    const bool load_to_registers = loader.PrepareLoadToRegisters(
        base_address, vertex_min, vertex_max, vs, input_default_attributes);
    const u32 max_attribute = vs.max_input_attribute_index;
    std::array<u32, 16> attribute_registers;
    u32 loaded_registers = 0;
    for (u32 attr = 0; attr <= max_attribute; ++attr) {
        attribute_registers[attr] = vs.GetRegisterForAttribute(attr);
        loaded_registers |= 1u << attribute_registers[attr];
    }
    // Every vertex overwrites the loaded registers. The others must read as zero, as in a new
    // ShaderUnit, so that only those left over from an earlier draw are cleared.
    const u32 used_inputs = std::min<u32>(pipeline.num_vertices, CHUNK_SIZE);
    for (u32 reg = 0; reg < vertex_batch.written_inputs.size(); ++reg) {
        u32& written = vertex_batch.written_inputs[reg];
        if (loaded_registers & (1u << reg)) {
            written = std::max(written, used_inputs);
            continue;
        }
        for (u32 i = 0; i < written; ++i) {
            vertex_batch.inputs[i][reg] = {};
        }
        written = 0;
    }

    const auto add_triangle = [this](const OutputVertex& v0, const OutputVertex& v1,
                                     const OutputVertex& v2) {
        rasterizer->AddTriangle(v0, v1, v2);
    };

    ShaderUnit shader_unit;
    AttributeBuffer attributes{};
    u32 miss_count = 0;
    u32 constants_loaded = 0;
    for (u32 chunk_start = 0; chunk_start < pipeline.num_vertices; chunk_start += CHUNK_SIZE) {
        const u32 chunk_end = std::min<u32>(chunk_start + CHUNK_SIZE, pipeline.num_vertices);
        const u32 first_miss = miss_count;

        for (u32 index = chunk_start; index < chunk_end; ++index) {
            const u32 vertex = get_vertex(index);

            if (is_indexed) {
                u64& last_miss = vertex_batch.last_miss[vertex];
                const u32 last_miss_index = static_cast<u32>(last_miss);
                if ((last_miss >> 32) == vertex_batch.draw_serial &&
                    miss_count - last_miss_index <= VERTEX_CACHE_SIZE) {
                    vertex_batch.refs[index - chunk_start] = last_miss_index;
                    continue;
                }
                last_miss = (static_cast<u64>(vertex_batch.draw_serial) << 32) | miss_count;
            }

            AttributeBuffer& input = vertex_batch.inputs[miss_count - first_miss];
            if (load_to_registers) {
                loader.LoadVertexToRegisters(vertex, input);
            } else {
                loader.LoadVertex(base_address, index, vertex, attributes,
                                  input_default_attributes);
                for (u32 attr = 0; attr <= max_attribute; ++attr) {
                    input[attribute_registers[attr]] = attributes[attr];
                }
            }
            vertex_batch.refs[index - chunk_start] = miss_count++;
        }

        const u32 new_vertices = miss_count - first_miss;
        if (load_to_registers && new_vertices > constants_loaded) {
            loader.LoadConstantsToRegisters(&vertex_batch.inputs[constants_loaded],
                                            new_vertices - constants_loaded);
            constants_loaded = new_vertices;
        }
        if (new_vertices > 0) {
            shader_engine->RunBatch(vs_setup, shader_unit, vertex_batch.inputs.data(),
                                    vertex_batch.outputs.data(), vs.output_mask, new_vertices);
        }
        for (u32 i = 0; i < new_vertices; ++i) {
            output_map.Make(vertex_batch.outputs[i],
                            vertex_batch.vertices[(first_miss + i) % VERTEX_RING_SIZE]);
        }

        for (u32 index = chunk_start; index < chunk_end; ++index) {
            const OutputVertex& vertex =
                vertex_batch.vertices[vertex_batch.refs[index - chunk_start] % VERTEX_RING_SIZE];
            primitive_assembler.SubmitVertex(vertex, add_triangle);
        }
    }
}

bool PicaCore::TrackRightEyeDraw() {
    const auto& framebuffer = regs.internal.framebuffer.framebuffer;
    const auto& rasterizer_regs = regs.internal.rasterizer;
    const PAddr color_buffer = framebuffer.GetColorBufferPhysicalAddress();
    const PAddr depth_buffer = framebuffer.GetDepthBufferPhysicalAddress();
    const u32 viewport_height = rasterizer_regs.viewport_size_y.Value();
    const s32 viewport_y = rasterizer_regs.viewport_corner.y.Value();
    const DrawnTarget& last = drawn_targets[last_drawn_target];
    if (color_buffer != last.color_buffer || depth_buffer != last.depth_buffer ||
        viewport_height != last.viewport_height || viewport_y != last.viewport_y) [[unlikely]] {
        const auto format = framebuffer.color_format.Value();
        const u32 bytes_per_pixel =
            static_cast<u32>(format) <= static_cast<u32>(FramebufferRegs::ColorFormat::RGBA4)
                ? FramebufferRegs::BytesPerColorPixel(format)
                : 4;
        const u32 stride = framebuffer.GetWidth() * bytes_per_pixel;
        last_drawn_target = (last_drawn_target + 1) % drawn_targets.size();
        drawn_targets[last_drawn_target] = {
            .color_buffer = color_buffer,
            .color_buffer_size = stride * framebuffer.GetHeight(),
            .stride = stride,
            .height = static_cast<s32>(framebuffer.GetHeight()),
            .depth_buffer = depth_buffer,
            .viewport_height = viewport_height,
            .viewport_y = viewport_y,
            .viewport_rows = static_cast<s32>(f24::FromRaw(viewport_height).ToFloat32() * 2),
        };
    }
    if (skipped_draws.color_buffer == 0 || color_buffer != skipped_draws.color_buffer ||
        viewport_height != skipped_draws.viewport_height ||
        (skipped_draws.check_viewport_y && viewport_y != skipped_draws.viewport_y)) {
        return false;
    }
    // The draw still takes its time on the emulated GPU.
    delay_generator.AddVertices(regs.internal.pipeline.num_vertices,
                                regs.internal.pipeline.triangle_topology);
    return true;
}

void PicaCore::SetTrackDrawnTargets(bool enable) {
    track_drawn_targets = enable;
    if (!enable) {
        skipped_draws = {};
        drawn_targets = {};
        last_drawn_target = 0;
    }
}

std::optional<PicaCore::DrawnTarget> PicaCore::FindDrawnTarget(PAddr address) const {
    for (u32 i = 0; i < drawn_targets.size(); i++) {
        const DrawnTarget& target =
            drawn_targets[(last_drawn_target + drawn_targets.size() - i) % drawn_targets.size()];
        if (target.color_buffer != 0 && target.stride != 0 && address >= target.color_buffer &&
            address < target.color_buffer + target.color_buffer_size) {
            return target;
        }
    }
    return std::nullopt;
}

template <class Archive>
void PicaCore::CommandList::serialize(Archive& ar, const u32 file_version) {
    ar & addr;
    ar & length;
    ar & current_index;
    if (Archive::is_loading::value) {
        const u8* ptr = Core::System::GetInstance().Memory().GetPhysicalPointer(addr);
        head = reinterpret_cast<const u32*>(ptr);
    }
}

SERIALIZE_IMPL(PicaCore::CommandList)

} // namespace Pica
