#include "shader/spirv.hpp"
#include "runtime/modules/console_shader.hpp"
#include <array>
#include <bit>
#include <cstring>
#include <initializer_list>

namespace xv::shader {
namespace {
// SPIR-V 1.3 core constants & opcodes
constexpr std::uint32_t spv_magic = 0x07230203u;
constexpr std::uint32_t spv_version_1_3 = 0x00010300u;
constexpr std::uint32_t spv_generator_xv = 0x58560001u;

enum Op : std::uint16_t {
    OpNop = 0,
    OpName = 5,
    OpEntryPoint = 15,
    OpExecutionMode = 16,
    OpCapability = 17,
    OpTypeVoid = 19,
    OpTypeBool = 20,
    OpTypeInt = 21,
    OpTypeFloat = 22,
    OpTypeVector = 23,
    OpTypeRuntimeArray = 29,
    OpTypeStruct = 30,
    OpTypePointer = 32,
    OpTypeFunction = 33,
    OpConstant = 43,
    OpConstantComposite = 44,
    OpFunction = 54,
    OpFunctionEnd = 56,
    OpVariable = 59,
    OpLoad = 61,
    OpStore = 62,
    OpAccessChain = 65,
    OpDecorate = 71,
    OpMemberDecorate = 72,
    OpCompositeExtract = 81,
    OpConvertFToU = 109,
    OpConvertFToS = 110,
    OpConvertSToF = 111,
    OpConvertUToF = 112,
    OpBitcast = 124,
    OpSNegate = 126,
    OpFNegate = 127,
    OpIAdd = 128,
    OpFAdd = 129,
    OpISub = 130,
    OpFSub = 131,
    OpIMul = 132,
    OpFMul = 133,
    OpShiftRightLogical = 194,
    OpShiftRightArithmetic = 195,
    OpShiftLeftLogical = 196,
    OpBitwiseOr = 197,
    OpBitwiseXor = 198,
    OpBitwiseAnd = 199,
    OpNot = 200,
    OpLabel = 248,
    OpReturn = 253,
    OpMemoryModel = 14,
};

constexpr std::uint32_t CapShader = 1;
constexpr std::uint32_t AddressingLogical = 0;
constexpr std::uint32_t MemoryGLSL450 = 1;

constexpr std::uint32_t ExecModelVertex = 0;
constexpr std::uint32_t ExecModelGeometry = 3;
constexpr std::uint32_t ExecModelFragment = 4;
constexpr std::uint32_t ExecModelGLCompute = 5;

constexpr std::uint32_t ExecModeInvocations = 0;
constexpr std::uint32_t ExecModeTriangles = 4;
constexpr std::uint32_t ExecModeOriginUpperLeft = 7;
constexpr std::uint32_t ExecModeLocalSize = 17;
constexpr std::uint32_t ExecModeOutputVertices = 22;
constexpr std::uint32_t ExecModeOutputTriangleStrip = 25;

constexpr std::uint32_t StorageInput = 1;
constexpr std::uint32_t StorageOutput = 3;
constexpr std::uint32_t StorageStorageBuffer = 12;

constexpr std::uint32_t DecBlock = 2;
constexpr std::uint32_t DecArrayStride = 6;
constexpr std::uint32_t DecBuiltIn = 11;
constexpr std::uint32_t DecBinding = 33;
constexpr std::uint32_t DecDescriptorSet = 34;
constexpr std::uint32_t DecOffset = 35;

constexpr std::uint32_t BuiltInPosition = 0;
constexpr std::uint32_t BuiltInGlobalInvocationId = 28;

class SpvBuilder {
  public:
    std::uint32_t next_id() { return bound_++; }

    static void emit_inst(std::vector<std::uint32_t> &sec, Op op,
                          std::initializer_list<std::uint32_t> operands) {
        const auto count = static_cast<std::uint32_t>(1 + operands.size());
        sec.push_back((count << 16) | static_cast<std::uint32_t>(op));
        sec.insert(sec.end(), operands.begin(), operands.end());
    }

    static void append_string(std::vector<std::uint32_t> &words, const char *str) {
        const std::size_t len = std::strlen(str) + 1;
        const std::size_t word_count = (len + 3) / 4;
        const std::size_t start = words.size();
        words.resize(start + word_count, 0);
        std::memcpy(words.data() + start, str, len);
    }

    void add_entry_point(std::uint32_t model, std::uint32_t func_id, const char *name,
                         std::initializer_list<std::uint32_t> interfaces) {
        std::vector<std::uint32_t> inst;
        inst.push_back(model);
        inst.push_back(func_id);
        append_string(inst, name);
        inst.insert(inst.end(), interfaces.begin(), interfaces.end());
        entry_points.push_back((static_cast<std::uint32_t>(1 + inst.size()) << 16) | OpEntryPoint);
        entry_points.insert(entry_points.end(), inst.begin(), inst.end());
    }

    std::vector<std::uint32_t> finish() const {
        std::vector<std::uint32_t> mod = {spv_magic, spv_version_1_3, spv_generator_xv, bound_, 0};
        // Capability Shader + Logical GLSL450
        emit_inst(mod, OpCapability, {CapShader});
        emit_inst(mod, OpMemoryModel, {AddressingLogical, MemoryGLSL450});
        for (const auto *sec :
             {&entry_points, &exec_modes, &decorations, &types_globals, &functions}) {
            mod.insert(mod.end(), sec->begin(), sec->end());
        }
        return mod;
    }

    std::vector<std::uint32_t> entry_points;
    std::vector<std::uint32_t> exec_modes;
    std::vector<std::uint32_t> decorations;
    std::vector<std::uint32_t> types_globals;
    std::vector<std::uint32_t> functions;

  private:
    std::uint32_t bound_ = 1;
};

std::vector<std::uint8_t> to_bytes(const std::vector<std::uint32_t> &words) {
    std::vector<std::uint8_t> bytes(words.size() * 4);
    if (!words.empty())
        std::memcpy(bytes.data(), words.data(), bytes.size());
    return bytes;
}

std::optional<std::uint32_t> inline_constant_bits(std::uint32_t src, const std::uint32_t *code,
                                                  std::size_t &pc, std::size_t end) {
    if (src >= 128 && src <= 192)
        return src - 128;
    if (src >= 193 && src <= 208)
        return static_cast<std::uint32_t>(-static_cast<std::int32_t>(src - 192));
    switch (src) {
    case 240:
        return std::bit_cast<std::uint32_t>(0.5f);
    case 241:
        return std::bit_cast<std::uint32_t>(-0.5f);
    case 242:
        return std::bit_cast<std::uint32_t>(1.0f);
    case 243:
        return std::bit_cast<std::uint32_t>(-1.0f);
    case 244:
        return std::bit_cast<std::uint32_t>(2.0f);
    case 245:
        return std::bit_cast<std::uint32_t>(-2.0f);
    case 246:
        return std::bit_cast<std::uint32_t>(4.0f);
    case 247:
        return std::bit_cast<std::uint32_t>(-4.0f);
    case 255:
        if (pc < end)
            return code[pc++];
        return std::nullopt;
    default:
        return std::nullopt;
    }
}
} // namespace

std::vector<std::uint32_t> make_standin_spirv(ShaderStage stage, std::uint32_t local_x,
                                              std::uint32_t local_y, std::uint32_t local_z) {
    SpvBuilder b;
    const auto t_void = b.next_id();
    const auto t_fn = b.next_id();
    SpvBuilder::emit_inst(b.types_globals, OpTypeVoid, {t_void});
    SpvBuilder::emit_inst(b.types_globals, OpTypeFunction, {t_fn, t_void});

    const auto fn_main = b.next_id();
    const auto lbl_entry = b.next_id();

    SpvBuilder::emit_inst(b.functions, OpFunction, {t_void, fn_main, 0, t_fn});
    SpvBuilder::emit_inst(b.functions, OpLabel, {lbl_entry});

    if (stage == ShaderStage::vertex) {
        const auto t_f32 = b.next_id();
        const auto t_v4f = b.next_id();
        const auto t_ptr_out_v4f = b.next_id();
        const auto c_zero = b.next_id();
        const auto c_vec0 = b.next_id();
        const auto v_pos = b.next_id();

        SpvBuilder::emit_inst(b.types_globals, OpTypeFloat, {t_f32, 32});
        SpvBuilder::emit_inst(b.types_globals, OpTypeVector, {t_v4f, t_f32, 4});
        SpvBuilder::emit_inst(b.types_globals, OpTypePointer,
                              {t_ptr_out_v4f, StorageOutput, t_v4f});
        SpvBuilder::emit_inst(b.types_globals, OpConstant, {t_f32, c_zero, 0});
        SpvBuilder::emit_inst(b.types_globals, OpConstantComposite,
                              {t_v4f, c_vec0, c_zero, c_zero, c_zero, c_zero});
        SpvBuilder::emit_inst(b.types_globals, OpVariable, {t_ptr_out_v4f, v_pos, StorageOutput});

        SpvBuilder::emit_inst(b.decorations, OpDecorate, {v_pos, DecBuiltIn, BuiltInPosition});
        b.add_entry_point(ExecModelVertex, fn_main, "main", {v_pos});
        SpvBuilder::emit_inst(b.functions, OpStore, {v_pos, c_vec0});
    } else if (stage == ShaderStage::pixel) {
        b.add_entry_point(ExecModelFragment, fn_main, "main", {});
        SpvBuilder::emit_inst(b.exec_modes, OpExecutionMode, {fn_main, ExecModeOriginUpperLeft});
    } else if (stage == ShaderStage::compute) {
        b.add_entry_point(ExecModelGLCompute, fn_main, "main", {});
        SpvBuilder::emit_inst(b.exec_modes, OpExecutionMode,
                              {fn_main, ExecModeLocalSize, std::max(local_x, 1u),
                               std::max(local_y, 1u), std::max(local_z, 1u)});
    } else {
        b.add_entry_point(ExecModelGeometry, fn_main, "main", {});
        SpvBuilder::emit_inst(b.exec_modes, OpExecutionMode, {fn_main, ExecModeTriangles});
        SpvBuilder::emit_inst(b.exec_modes, OpExecutionMode, {fn_main, ExecModeInvocations, 1});
        SpvBuilder::emit_inst(b.exec_modes, OpExecutionMode,
                              {fn_main, ExecModeOutputTriangleStrip});
        SpvBuilder::emit_inst(b.exec_modes, OpExecutionMode, {fn_main, ExecModeOutputVertices, 1});
    }

    SpvBuilder::emit_inst(b.functions, OpReturn, {});
    SpvBuilder::emit_inst(b.functions, OpFunctionEnd, {});
    return b.finish();
}

std::vector<std::uint8_t> make_standin_spirv_bytes(ShaderStage stage, std::uint32_t local_x,
                                                   std::uint32_t local_y, std::uint32_t local_z) {
    return to_bytes(make_standin_spirv(stage, local_x, local_y, local_z));
}

std::vector<std::uint32_t> translate_rdna_compute_spirv(std::span<const std::uint32_t> words,
                                                        std::string *why, std::uint32_t local_x,
                                                        std::uint32_t local_y,
                                                        std::uint32_t local_z) {
    SpvBuilder b;
    const auto t_void = b.next_id();
    const auto t_fn = b.next_id();
    const auto t_u32 = b.next_id();
    const auto t_i32 = b.next_id();
    const auto t_f32 = b.next_id();
    const auto t_v3u = b.next_id();
    const auto t_ptr_in_v3u = b.next_id();
    const auto t_rarray_u32 = b.next_id();
    const auto t_ssbo_struct = b.next_id();
    const auto t_ptr_ssbo_struct = b.next_id();
    const auto t_ptr_ssbo_u32 = b.next_id();

    SpvBuilder::emit_inst(b.types_globals, OpTypeVoid, {t_void});
    SpvBuilder::emit_inst(b.types_globals, OpTypeFunction, {t_fn, t_void});
    SpvBuilder::emit_inst(b.types_globals, OpTypeInt, {t_u32, 32, 0});
    SpvBuilder::emit_inst(b.types_globals, OpTypeInt, {t_i32, 32, 1});
    SpvBuilder::emit_inst(b.types_globals, OpTypeFloat, {t_f32, 32});
    SpvBuilder::emit_inst(b.types_globals, OpTypeVector, {t_v3u, t_u32, 3});
    SpvBuilder::emit_inst(b.types_globals, OpTypePointer, {t_ptr_in_v3u, StorageInput, t_v3u});
    SpvBuilder::emit_inst(b.types_globals, OpTypeRuntimeArray, {t_rarray_u32, t_u32});
    SpvBuilder::emit_inst(b.types_globals, OpTypeStruct, {t_ssbo_struct, t_rarray_u32});
    SpvBuilder::emit_inst(b.types_globals, OpTypePointer,
                          {t_ptr_ssbo_struct, StorageStorageBuffer, t_ssbo_struct});
    SpvBuilder::emit_inst(b.types_globals, OpTypePointer,
                          {t_ptr_ssbo_u32, StorageStorageBuffer, t_u32});

    SpvBuilder::emit_inst(b.decorations, OpDecorate, {t_rarray_u32, DecArrayStride, 4});
    SpvBuilder::emit_inst(b.decorations, OpMemberDecorate, {t_ssbo_struct, 0, DecOffset, 0});
    SpvBuilder::emit_inst(b.decorations, OpDecorate, {t_ssbo_struct, DecBlock});

    const auto var_gid = b.next_id();
    SpvBuilder::emit_inst(b.types_globals, OpVariable, {t_ptr_in_v3u, var_gid, StorageInput});
    SpvBuilder::emit_inst(b.decorations, OpDecorate,
                          {var_gid, DecBuiltIn, BuiltInGlobalInvocationId});

    const auto var_ssbo = b.next_id();
    SpvBuilder::emit_inst(b.types_globals, OpVariable,
                          {t_ptr_ssbo_struct, var_ssbo, StorageStorageBuffer});
    SpvBuilder::emit_inst(b.decorations, OpDecorate, {var_ssbo, DecDescriptorSet, 0});
    SpvBuilder::emit_inst(b.decorations, OpDecorate, {var_ssbo, DecBinding, 0});

    std::vector<std::pair<std::uint32_t, std::uint32_t>> u32_consts;
    auto const_u32 = [&](std::uint32_t val) {
        for (const auto &[k, id] : u32_consts)
            if (k == val)
                return id;
        const auto id = b.next_id();
        SpvBuilder::emit_inst(b.types_globals, OpConstant, {t_u32, id, val});
        u32_consts.emplace_back(val, id);
        return id;
    };

    const auto c_zero = const_u32(0);
    const auto fn_main = b.next_id();
    const auto lbl_entry = b.next_id();

    b.add_entry_point(ExecModelGLCompute, fn_main, "main", {var_gid, var_ssbo});
    SpvBuilder::emit_inst(b.exec_modes, OpExecutionMode,
                          {fn_main, ExecModeLocalSize, std::max(local_x, 1u), std::max(local_y, 1u),
                           std::max(local_z, 1u)});

    SpvBuilder::emit_inst(b.functions, OpFunction, {t_void, fn_main, 0, t_fn});
    SpvBuilder::emit_inst(b.functions, OpLabel, {lbl_entry});

    const auto gid_vec = b.next_id();
    const auto gid_x = b.next_id();
    SpvBuilder::emit_inst(b.functions, OpLoad, {t_v3u, gid_vec, var_gid});
    SpvBuilder::emit_inst(b.functions, OpCompositeExtract, {t_u32, gid_x, gid_vec, 0});

    std::array<std::uint32_t, 128> sgpr{};
    std::array<std::uint32_t, 256> vgpr{};
    sgpr.fill(c_zero);
    vgpr.fill(c_zero);
    vgpr[0] = gid_x;

    auto read_src = [&](std::uint32_t src, std::size_t &pc) -> std::optional<std::uint32_t> {
        if (src < 106)
            return sgpr[src];
        if (src == 124) // NULL / zero
            return c_zero;
        if (src >= 256 && src < 512)
            return vgpr[src - 256];
        if (const auto imm = inline_constant_bits(src, words.data(), pc, words.size()))
            return const_u32(*imm);
        return std::nullopt;
    };

    auto as_f32 = [&](std::uint32_t u_id) {
        const auto id = b.next_id();
        SpvBuilder::emit_inst(b.functions, OpBitcast, {t_f32, id, u_id});
        return id;
    };
    auto as_i32 = [&](std::uint32_t u_id) {
        const auto id = b.next_id();
        SpvBuilder::emit_inst(b.functions, OpBitcast, {t_i32, id, u_id});
        return id;
    };
    auto to_u32 = [&](std::uint32_t other_id) {
        const auto id = b.next_id();
        SpvBuilder::emit_inst(b.functions, OpBitcast, {t_u32, id, other_id});
        return id;
    };

    bool ended = false;
    for (std::size_t pc = 0; pc < words.size();) {
        const std::uint32_t w0 = words[pc++];
        if (w0 == 0xbf810000u) { // s_endpgm
            ended = true;
            break;
        }
        // SOPP (0xbf800000 .. 0xbfffffff): s_nop (0), s_waitcnt (12), hints
        if ((w0 >> 23) == 0x17fu) {
            const std::uint32_t op = (w0 >> 16) & 0x7fu;
            if (op == 0 || op == 12 || op == 16 || op == 32)
                continue;
            if (why)
                *why = "unsupported SOPP opcode " + std::to_string(op);
            return {};
        }
        // SOP1 (101111101 sdst[6:0] op[7:0] ssrc0[7:0])
        if ((w0 >> 23) == 0x17du) {
            const std::uint32_t sdst = (w0 >> 16) & 0x7fu;
            const std::uint32_t op = (w0 >> 8) & 0xffu;
            const auto s0 = read_src(w0 & 0xffu, pc);
            if (!s0 || sdst >= sgpr.size()) {
                if (why)
                    *why = "unsupported SOP1 operand";
                return {};
            }
            if (op == 3 || op == 0) { // s_mov_b32 (RDNA=3, GCN=0)
                sgpr[sdst] = *s0;
            } else if (op == 7 || op == 4) { // s_not_b32
                const auto res = b.next_id();
                SpvBuilder::emit_inst(b.functions, OpNot, {t_u32, res, *s0});
                sgpr[sdst] = res;
            } else {
                if (why)
                    *why = "unsupported SOP1 opcode " + std::to_string(op);
                return {};
            }
            continue;
        }
        // SOPK (1011 op[4:0] sdst[6:0] simm16[15:0])
        if ((w0 >> 28) == 0xbu && (w0 >> 23) < 0x17du) {
            const std::uint32_t op = (w0 >> 23) & 0x1fu;
            const std::uint32_t sdst = (w0 >> 16) & 0x7fu;
            const auto imm = static_cast<std::uint32_t>(
                static_cast<std::int32_t>(static_cast<std::int16_t>(w0 & 0xffffu)));
            if (op == 0 && sdst < sgpr.size()) { // s_movk_i32
                sgpr[sdst] = const_u32(imm);
                continue;
            }
            if (why)
                *why = "unsupported SOPK opcode " + std::to_string(op);
            return {};
        }
        // SOP2 (10 op[6:0] sdst[6:0] ssrc1[7:0] ssrc0[7:0])
        if ((w0 >> 30) == 0x2u) {
            const std::uint32_t op = (w0 >> 23) & 0x7fu;
            const std::uint32_t sdst = (w0 >> 16) & 0x7fu;
            const auto s0 = read_src(w0 & 0xffu, pc);
            const auto s1 = read_src((w0 >> 8) & 0xffu, pc);
            if (!s0 || !s1 || sdst >= sgpr.size()) {
                if (why)
                    *why = "unsupported SOP2 operand";
                return {};
            }
            const auto res = b.next_id();
            switch (op) {
            case 0:
            case 2:
                SpvBuilder::emit_inst(b.functions, OpIAdd, {t_u32, res, *s0, *s1});
                break;
            case 1:
            case 3:
                SpvBuilder::emit_inst(b.functions, OpISub, {t_u32, res, *s0, *s1});
                break;
            case 14:
                SpvBuilder::emit_inst(b.functions, OpBitwiseAnd, {t_u32, res, *s0, *s1});
                break;
            case 16:
                SpvBuilder::emit_inst(b.functions, OpBitwiseOr, {t_u32, res, *s0, *s1});
                break;
            case 18:
                SpvBuilder::emit_inst(b.functions, OpBitwiseXor, {t_u32, res, *s0, *s1});
                break;
            case 28:
            case 30: {
                const auto mask = const_u32(31u);
                const auto sh = b.next_id();
                SpvBuilder::emit_inst(b.functions, OpBitwiseAnd, {t_u32, sh, *s1, mask});
                SpvBuilder::emit_inst(b.functions,
                                      op == 28 ? OpShiftLeftLogical : OpShiftRightLogical,
                                      {t_u32, res, *s0, sh});
                break;
            }
            case 36:
                SpvBuilder::emit_inst(b.functions, OpIMul, {t_u32, res, *s0, *s1});
                break;
            default:
                if (why)
                    *why = "unsupported SOP2 opcode " + std::to_string(op);
                return {};
            }
            sgpr[sdst] = res;
            continue;
        }
        // VOP1 (0111111 vdst[7:0] op[7:0] src0[8:0])
        if ((w0 >> 25) == 0x3fu) {
            const std::uint32_t vdst = (w0 >> 17) & 0xffu;
            const std::uint32_t op = (w0 >> 9) & 0xffu;
            const auto s0 = read_src(w0 & 0x1ffu, pc);
            if (!s0) {
                if (why)
                    *why = "unsupported VOP1 operand";
                return {};
            }
            if (op == 0) { // v_nop
                continue;
            } else if (op == 1) { // v_mov_b32
                vgpr[vdst] = *s0;
            } else if (op == 5) { // v_cvt_f32_i32
                const auto i = as_i32(*s0);
                const auto f = b.next_id();
                SpvBuilder::emit_inst(b.functions, OpConvertSToF, {t_f32, f, i});
                vgpr[vdst] = to_u32(f);
            } else if (op == 6) { // v_cvt_f32_u32
                const auto f = b.next_id();
                SpvBuilder::emit_inst(b.functions, OpConvertUToF, {t_f32, f, *s0});
                vgpr[vdst] = to_u32(f);
            } else if (op == 7) { // v_cvt_u32_f32
                const auto f = as_f32(*s0);
                const auto u = b.next_id();
                SpvBuilder::emit_inst(b.functions, OpConvertFToU, {t_u32, u, f});
                vgpr[vdst] = u;
            } else if (op == 8) { // v_cvt_i32_f32
                const auto f = as_f32(*s0);
                const auto i = b.next_id();
                SpvBuilder::emit_inst(b.functions, OpConvertFToS, {t_i32, i, f});
                vgpr[vdst] = to_u32(i);
            } else if (op == 39) { // v_not_b32
                const auto res = b.next_id();
                SpvBuilder::emit_inst(b.functions, OpNot, {t_u32, res, *s0});
                vgpr[vdst] = res;
            } else {
                if (why)
                    *why = "unsupported VOP1 opcode " + std::to_string(op);
                return {};
            }
            continue;
        }
        // VOP2 (0 op[5:0] vdst[7:0] vsrc1[7:0] src0[8:0])
        if ((w0 >> 31) == 0u) {
            const std::uint32_t op = (w0 >> 25) & 0x3fu;
            const std::uint32_t vdst = (w0 >> 17) & 0xffu;
            const std::uint32_t vsrc1 = vgpr[(w0 >> 9) & 0xffu];
            const auto s0 = read_src(w0 & 0x1ffu, pc);
            if (!s0) {
                if (why)
                    *why = "unsupported VOP2 operand";
                return {};
            }
            switch (op) {
            case 3: { // v_add_f32
                const auto f0 = as_f32(*s0), f1 = as_f32(vsrc1), r = b.next_id();
                SpvBuilder::emit_inst(b.functions, OpFAdd, {t_f32, r, f0, f1});
                vgpr[vdst] = to_u32(r);
                break;
            }
            case 4: { // v_sub_f32
                const auto f0 = as_f32(*s0), f1 = as_f32(vsrc1), r = b.next_id();
                SpvBuilder::emit_inst(b.functions, OpFSub, {t_f32, r, f0, f1});
                vgpr[vdst] = to_u32(r);
                break;
            }
            case 5: { // v_subrev_f32
                const auto f0 = as_f32(*s0), f1 = as_f32(vsrc1), r = b.next_id();
                SpvBuilder::emit_inst(b.functions, OpFSub, {t_f32, r, f1, f0});
                vgpr[vdst] = to_u32(r);
                break;
            }
            case 8: { // v_mul_f32
                const auto f0 = as_f32(*s0), f1 = as_f32(vsrc1), r = b.next_id();
                SpvBuilder::emit_inst(b.functions, OpFMul, {t_f32, r, f0, f1});
                vgpr[vdst] = to_u32(r);
                break;
            }
            case 22:
            case 26: { // v_lshrrev_b32 (22), v_lshlrev_b32 (26) -> shift vsrc1 by (src0 & 31)
                const auto sh = b.next_id(), r = b.next_id();
                SpvBuilder::emit_inst(b.functions, OpBitwiseAnd, {t_u32, sh, *s0, const_u32(31u)});
                SpvBuilder::emit_inst(b.functions,
                                      op == 26 ? OpShiftLeftLogical : OpShiftRightLogical,
                                      {t_u32, r, vsrc1, sh});
                vgpr[vdst] = r;
                break;
            }
            case 27: { // v_and_b32
                const auto r = b.next_id();
                SpvBuilder::emit_inst(b.functions, OpBitwiseAnd, {t_u32, r, *s0, vsrc1});
                vgpr[vdst] = r;
                break;
            }
            case 28: { // v_or_b32
                const auto r = b.next_id();
                SpvBuilder::emit_inst(b.functions, OpBitwiseOr, {t_u32, r, *s0, vsrc1});
                vgpr[vdst] = r;
                break;
            }
            case 29: { // v_xor_b32
                const auto r = b.next_id();
                SpvBuilder::emit_inst(b.functions, OpBitwiseXor, {t_u32, r, *s0, vsrc1});
                vgpr[vdst] = r;
                break;
            }
            case 37: { // v_add_nc_u32
                const auto r = b.next_id();
                SpvBuilder::emit_inst(b.functions, OpIAdd, {t_u32, r, *s0, vsrc1});
                vgpr[vdst] = r;
                break;
            }
            case 38: { // v_sub_nc_u32
                const auto r = b.next_id();
                SpvBuilder::emit_inst(b.functions, OpISub, {t_u32, r, *s0, vsrc1});
                vgpr[vdst] = r;
                break;
            }
            case 39: { // v_subrev_nc_u32
                const auto r = b.next_id();
                SpvBuilder::emit_inst(b.functions, OpISub, {t_u32, r, vsrc1, *s0});
                vgpr[vdst] = r;
                break;
            }
            case 43: { // v_fmac_f32: vdst = s0 * vsrc1 + vdst
                const auto f0 = as_f32(*s0), f1 = as_f32(vsrc1), f2 = as_f32(vgpr[vdst]);
                const auto prod = b.next_id(), sum = b.next_id();
                SpvBuilder::emit_inst(b.functions, OpFMul, {t_f32, prod, f0, f1});
                SpvBuilder::emit_inst(b.functions, OpFAdd, {t_f32, sum, prod, f2});
                vgpr[vdst] = to_u32(sum);
                break;
            }
            default:
                if (why)
                    *why = "unsupported VOP2 opcode " + std::to_string(op);
                return {};
            }
            continue;
        }
        // MUBUF (111000 op[6:0] ... 64-bit): buffer_load_dword (12 / 16) & buffer_store_dword (24 /
        // 28)
        if ((w0 >> 26) == 0x38u && pc < words.size()) {
            const std::uint32_t w1 = words[pc++];
            const std::uint32_t op = (w0 >> 18) & 0x7fu;
            const bool offen = ((w0 >> 12) & 1u) != 0;
            const bool idxen = ((w0 >> 13) & 1u) != 0;
            const std::uint32_t byte_offset = w0 & 0xfffu;
            const std::uint32_t vaddr = w1 & 0xffu;
            const std::uint32_t vdata = (w1 >> 8) & 0xffu;

            std::uint32_t word_index = const_u32(byte_offset / 4u);
            if (offen || idxen) {
                const auto dyn_bytes = vgpr[vaddr];
                std::uint32_t dyn_words = dyn_bytes;
                if (offen) {
                    const auto shifted = b.next_id();
                    SpvBuilder::emit_inst(b.functions, OpShiftRightLogical,
                                          {t_u32, shifted, dyn_bytes, const_u32(2u)});
                    dyn_words = shifted;
                }
                const auto sum = b.next_id();
                SpvBuilder::emit_inst(b.functions, OpIAdd, {t_u32, sum, dyn_words, word_index});
                word_index = sum;
            }

            const auto ptr = b.next_id();
            SpvBuilder::emit_inst(b.functions, OpAccessChain,
                                  {t_ptr_ssbo_u32, ptr, var_ssbo, c_zero, word_index});
            if (op == 12 || op == 16) { // buffer_load_dword (GCN=12, RDNA=16)
                const auto loaded = b.next_id();
                SpvBuilder::emit_inst(b.functions, OpLoad, {t_u32, loaded, ptr});
                vgpr[vdata] = loaded;
            } else if (op == 24 || op == 28) { // buffer_store_dword (GCN=24, RDNA=28)
                SpvBuilder::emit_inst(b.functions, OpStore, {ptr, vgpr[vdata]});
            } else {
                if (why)
                    *why = "unsupported MUBUF opcode " + std::to_string(op);
                return {};
            }
            continue;
        }
        // SMEM 64-bit scalar load (111101 ...): prologue descriptor loads -> ignore safely in
        // direct SSBO mode
        if ((w0 >> 26) == 0x3du && pc < words.size()) {
            ++pc;
            continue;
        }
        if (why)
            *why = "unsupported RDNA instruction word";
        return {};
    }

    if (!ended) {
        if (why)
            *why = "missing s_endpgm";
        return {};
    }

    SpvBuilder::emit_inst(b.functions, OpReturn, {});
    SpvBuilder::emit_inst(b.functions, OpFunctionEnd, {});
    return b.finish();
}

std::optional<std::vector<std::uint8_t>>
translate_container_spirv(ShaderStage stage, std::span<const std::uint8_t> container,
                          std::string *why) {
    const auto words = runtime::modules::console_shader_code(container);
    if (words.empty()) {
        if (why)
            *why = "no console shader machine code found in container";
        return std::nullopt;
    }
    if (stage == ShaderStage::compute) {
        auto spv = translate_rdna_compute_spirv(words, why);
        if (!spv.empty())
            return to_bytes(spv);
        return std::nullopt;
    }
    if (why)
        *why = "direct non-compute SPIR-V stage delegates to HLSL->SPIR-V";
    return std::nullopt;
}
} // namespace xv::shader
