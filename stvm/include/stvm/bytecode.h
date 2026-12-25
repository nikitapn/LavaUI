/* stvm bytecode -- instruction set and module container format.
 *
 * Plain C99 so the same header serves the C++ compiler backend and the C VM.
 * The single X-macro table below is the only place an opcode is defined; the
 * emitter, the disassembler and the interpreter all derive from it, so they
 * cannot drift apart.
 *
 * Machine model
 * -------------
 *   - 32-bit word register machine. A word is an int32 or an IEEE-754 float,
 *     interpreted by the opcode (BOOL is an int32 that is 0 or 1).
 *   - Each call frame owns a contiguous run of register slots (`locals`).
 *     Slots [0, nparams) receive the arguments; the rest hold SSA values,
 *     the per-function constant pool, the shared call-argument block, and
 *     scratch registers.
 *   - Globals live in a module-wide array that survives across calls, which is
 *     what makes retained PLC state and hot-swapping workable.
 *   - Operand fields are single bytes laid out right after the opcode, and
 *     multi-byte immediates are little-endian and NOT alignment-padded, so
 *     code can live in flash at any offset.
 */

#ifndef STVM_BYTECODE_H
#define STVM_BYTECODE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ================================================================== */
/* Register ISA                                                        */
/* ================================================================== */

typedef enum {
  STVM_RF_NONE = 0, /* --                        0 bytes */
  STVM_RF_R,        /* r                         1 */
  STVM_RF_RR,       /* dst, src                  2 */
  STVM_RF_RRR,      /* dst, a, b                 3 */
  STVM_RF_RRRR,     /* dst, a, b, c              4 */
  STVM_RF_R_I8,     /* dst, imm8                 2 */
  STVM_RF_R_I32,    /* dst, imm32                5 */
  STVM_RF_R_F32,    /* dst, f32                  5 */
  STVM_RF_RR_U8,    /* dst, src, imm8            3 */
  STVM_RF_R_U16,    /* r, u16                    3 */
  STVM_RF_REL16,    /* rel16                     2 */
  STVM_RF_R_REL16,  /* src, rel16                3 */
  STVM_RF_CALL,     /* dst, func:u16, argbase    4 */
  STVM_RF_SYS,      /* num:u8, r                 2 */
  STVM_RF_SYS2      /* num:u8, r0, r1            3 */
} stvm_reg_fmt_t;

/*  X(NAME, opcode, operand format, semantics)  */
#define STVM_REG_OPCODE_TABLE(X)                                               \
  X(NOP,     0x00, STVM_RF_NONE,    "--")                                      \
  X(HALT,    0x01, STVM_RF_NONE,    "--")                                      \
  X(MOV,     0x02, STVM_RF_RR,      "dst = src")                               \
  /* -- constants -- */                                                        \
  X(LDI8,    0x10, STVM_RF_R_I8,    "dst = imm8")                              \
  X(LDI32,   0x11, STVM_RF_R_I32,   "dst = imm32")                             \
  X(LDF,     0x12, STVM_RF_R_F32,   "dst = f32")                               \
  /* -- globals -- */                                                          \
  X(GLD,     0x22, STVM_RF_R_U16,   "dst = global[u16]")                       \
  X(GST,     0x23, STVM_RF_R_U16,   "global[u16] = src")                       \
  /* -- integer arithmetic -- */                                               \
  X(ADD_I,   0x30, STVM_RF_RRR,     "dst = a + b")                             \
  X(SUB_I,   0x31, STVM_RF_RRR,     "dst = a - b")                             \
  X(MUL_I,   0x32, STVM_RF_RRR,     "dst = a * b")                             \
  X(DIV_I,   0x33, STVM_RF_RRR,     "dst = a / b")                             \
  X(MOD_I,   0x34, STVM_RF_RRR,     "dst = a % b")                             \
  X(NEG_I,   0x35, STVM_RF_RR,      "dst = -src")                              \
  X(DIV_U,   0x36, STVM_RF_RRR,     "dst = a / b (unsigned)")                  \
  X(MOD_U,   0x37, STVM_RF_RRR,     "dst = a % b (unsigned)")                  \
  /* -- bitwise -- */                                                          \
  X(AND,     0x38, STVM_RF_RRR,     "dst = a & b")                             \
  X(OR,      0x39, STVM_RF_RRR,     "dst = a | b")                             \
  X(XOR,     0x3A, STVM_RF_RRR,     "dst = a ^ b")                             \
  X(SHL,     0x3B, STVM_RF_RRR,     "dst = a << b")                            \
  X(SHR_S,   0x3C, STVM_RF_RRR,     "dst = a >> b (arithmetic)")               \
  X(SHR_U,   0x3D, STVM_RF_RRR,     "dst = a >> b (logical)")                  \
  /* -- float arithmetic -- */                                                 \
  X(ADD_F,   0x40, STVM_RF_RRR,     "dst = a + b")                             \
  X(SUB_F,   0x41, STVM_RF_RRR,     "dst = a - b")                             \
  X(MUL_F,   0x42, STVM_RF_RRR,     "dst = a * b")                             \
  X(DIV_F,   0x43, STVM_RF_RRR,     "dst = a / b")                             \
  X(NEG_F,   0x44, STVM_RF_RR,      "dst = -src")                              \
  /* -- integer comparison -> BOOL -- */                                       \
  X(EQ_I,    0x50, STVM_RF_RRR,     "dst = a == b")                            \
  X(NE_I,    0x51, STVM_RF_RRR,     "dst = a != b")                            \
  X(LT_S,    0x52, STVM_RF_RRR,     "dst = a < b   (signed)")                  \
  X(LE_S,    0x53, STVM_RF_RRR,     "dst = a <= b  (signed)")                  \
  X(GT_S,    0x54, STVM_RF_RRR,     "dst = a > b   (signed)")                  \
  X(GE_S,    0x55, STVM_RF_RRR,     "dst = a >= b  (signed)")                  \
  X(LT_U,    0x56, STVM_RF_RRR,     "dst = a < b   (unsigned)")                \
  X(LE_U,    0x57, STVM_RF_RRR,     "dst = a <= b  (unsigned)")                \
  X(GT_U,    0x58, STVM_RF_RRR,     "dst = a > b   (unsigned)")                \
  X(GE_U,    0x59, STVM_RF_RRR,     "dst = a >= b  (unsigned)")                \
  /* -- float comparison -> BOOL (ordered) -- */                               \
  X(EQ_F,    0x60, STVM_RF_RRR,     "dst = a == b")                            \
  X(NE_F,    0x61, STVM_RF_RRR,     "dst = a != b")                            \
  X(LT_F,    0x62, STVM_RF_RRR,     "dst = a < b")                             \
  X(LE_F,    0x63, STVM_RF_RRR,     "dst = a <= b")                            \
  X(GT_F,    0x64, STVM_RF_RRR,     "dst = a > b")                             \
  X(GE_F,    0x65, STVM_RF_RRR,     "dst = a >= b")                            \
  /* -- conversions -- */                                                      \
  X(I2F,     0x68, STVM_RF_RR,      "dst = (float)src")                        \
  X(F2I,     0x69, STVM_RF_RR,      "dst = (int)src")                          \
  X(TRUNC_B, 0x6A, STVM_RF_RR,      "dst = src & 1")                           \
  X(EXT_B,   0x6B, STVM_RF_RR,      "dst = src ? 1 : 0")                       \
  X(U2F,     0x6C, STVM_RF_RR,      "dst = (float)(unsigned)src")              \
  X(F2U,     0x6D, STVM_RF_RR,      "dst = (unsigned)src")                     \
  X(MASK,    0x6E, STVM_RF_RR_U8,   "dst = src & ((1<<n)-1)")                  \
  X(SEXTN,   0x6F, STVM_RF_RR_U8,   "dst = sign_extend(src, n)")               \
  /* -- control flow -- */                                                     \
  X(JMP,     0x70, STVM_RF_REL16,   "--")                                      \
  X(JZ,      0x71, STVM_RF_R_REL16, "branch if src == 0")                      \
  X(JNZ,     0x72, STVM_RF_R_REL16, "branch if src != 0")                      \
  /* CALL takes its arguments from a contiguous register block starting at    \
   * argbase -- the callee's num_params says how many. The result lands in    \
   * dst, in the caller's frame. */                                            \
  X(CALL,    0x78, STVM_RF_CALL,    "dst = func(args at argbase..)")           \
  X(RET,     0x79, STVM_RF_NONE,    "--")                                      \
  X(RET_V,   0x7A, STVM_RF_R,       "return src")                              \
  /* The register operand(s) carry the syscall argument(s) and optional result. */ \
  X(SYSCALL2,0x7E, STVM_RF_SYS2,    "depends on 2-arg syscall")                \
  X(SYSCALL, 0x7F, STVM_RF_SYS,     "depends on syscall")                      \
  X(SELECT,  0x83, STVM_RF_RRRR,    "dst = c ? a : b")

typedef enum {
#define STVM_DEFINE_REG_OPCODE(name, code, fmt, eff) STVM_ROP_##name = code,
  STVM_REG_OPCODE_TABLE(STVM_DEFINE_REG_OPCODE)
#undef STVM_DEFINE_REG_OPCODE
  STVM_ROP__INVALID = 0xFF
} stvm_reg_opcode_t;

/* Bytes of operand data following the opcode. */
static inline int stvm_reg_fmt_size(stvm_reg_fmt_t f) {
  switch (f) {
    case STVM_RF_NONE:     return 0;
    case STVM_RF_R:        return 1;
    case STVM_RF_RR:       return 2;
    case STVM_RF_SYS:      return 2;
    case STVM_RF_SYS2:     return 3;
    case STVM_RF_REL16:    return 2;
    case STVM_RF_RRR:      return 3;
    case STVM_RF_RR_U8:    return 3;
    case STVM_RF_R_U16:    return 3;
    case STVM_RF_R_REL16:  return 3;
    case STVM_RF_RRRR:     return 4;
    case STVM_RF_CALL:     return 4;
    case STVM_RF_R_I8:     return 2;
    case STVM_RF_R_I32:    return 5;
    case STVM_RF_R_F32:    return 5;
    default:               return -1;
  }
}

const char *stvm_reg_op_name(uint8_t op);
stvm_reg_fmt_t stvm_reg_op_fmt(uint8_t op);

/* ================================================================== */
/* Quality codes -- OPC UA StatusCode                                  */
/* ================================================================== */

/* A quality word is an OPC UA StatusCode (Part 4, Annex A). Only the top two
 * "severity" bits carry language semantics; the rest is diagnostic detail that
 * the compiler propagates untouched, so a code arriving from an OPC UA server
 * reaches the historian intact.
 *
 * Severity ordering is the propagation lattice: Good < Uncertain < Bad, and
 * "worst wins" unless a short-circuit rule applies (see README).
 *
 * The named sub-codes below are the handful this runtime raises itself. Any
 * other 32-bit code passes through unchanged -- check exact values against the
 * official StatusCode table before relying on a specific one. */
#define STVM_Q_SEVERITY_MASK 0xC0000000u
#define STVM_Q_GOOD          0x00000000u
#define STVM_Q_UNCERTAIN     0x40000000u
#define STVM_Q_BAD           0x80000000u

#define STVM_Q_BAD_NO_COMMUNICATION       0x80310000u
#define STVM_Q_BAD_WAITING_INITIAL_DATA   0x80320000u
#define STVM_Q_BAD_OUT_OF_SERVICE         0x808D0000u
#define STVM_Q_UNCERTAIN_LAST_USABLE      0x40900000u
#define STVM_Q_UNCERTAIN_SUBSTITUTE       0x40920000u

static inline uint32_t stvm_q_severity(uint32_t q) { return q & STVM_Q_SEVERITY_MASK; }
static inline int stvm_q_is_good(uint32_t q) { return stvm_q_severity(q) == STVM_Q_GOOD; }

/* The propagation join: higher severity wins, ties keep the left operand so a
 * specific sub-code survives in preference to a bare severity. */
static inline uint32_t stvm_q_worst(uint32_t a, uint32_t b) {
  return stvm_q_severity(b) > stvm_q_severity(a) ? b : a;
}

/* Syscall numbers -- the VM's only interface to the host/board. Extend this to
 * reach GPIO, timers, fieldbus, etc. on the target. */
typedef enum {
  STVM_SYS_PRINT_INT    = 0,
  STVM_SYS_PRINT_REAL   = 1,
  STVM_SYS_PRINT_BOOL   = 2,
  STVM_SYS_TICKS_MS     = 3,  /* -- ms */
  /* LavaForge hardware & inter-controller I/O */
  STVM_SYS_POWER_MADE   = 10, /* -- watts (f32) */
  STVM_SYS_POWER_USED   = 11, /* -- watts (f32) */
  STVM_SYS_TURBINE_FLOW = 12, /* partId -- m3/s (f32) */
  STVM_SYS_TURBINE_HEAD = 13, /* partId -- meters (f32) */
  STVM_SYS_GATE_OPEN    = 14, /* partId -- 0..1 (f32) */
  STVM_SYS_SET_GATE     = 15, /* partId open -- */
  STVM_SYS_SET_TURBINE  = 16, /* partId on -- */
  STVM_SYS_PUBLISH_REAL = 17, /* channel val -- */
  STVM_SYS_PUBLISH_BOOL = 18, /* channel val -- */
  STVM_SYS_SET_PUMP     = 19, /* partId on -- */
  STVM_SYS_TANK_LEVEL   = 20, /* partId -- 0..1 (f32) */
  STVM_SYS_WATER_DEPTH  = 21  /* partId -- meters (f32) */
} stvm_syscall_t;

/* ------------------------------------------------------------------ */
/* Module container                                                    */
/* ------------------------------------------------------------------ */

#define STVM_MAGIC   0x4D565453u /* "STVM" little-endian */
#define STVM_VERSION 2u

/* header.flags bit 0: marks register-ISA modules. Required by stvm_module_load
 * so stale pre-removal stack-ISA images are rejected cleanly. */
#define STVM_FLAG_REGISTER 0x0001u

/* On-disk layout (all little-endian, structs are 4-byte aligned):
 *
 *   stvm_header_t                       header
 *   stvm_func_entry_t[header.num_funcs] function table
 *   stvm_tag_t[header.num_tags]         external (remote) tag bindings
 *   uint8_t[header.code_size]           code blob
 *   uint32_t[header.num_globals]        global initialisers
 *   char[header.strings_size]           NUL-separated string blob
 */
typedef struct {
  uint32_t magic;
  uint16_t version;
  uint16_t flags;
  uint16_t num_funcs;
  uint16_t num_globals;
  uint16_t entry_func;   /* index of the PROGRAM body */
  uint16_t num_tags;
  uint32_t code_size;
  uint32_t strings_size;
} stvm_header_t;

/* Binds a VAR_EXTERNAL declaration to the two globals holding its value and its
 * quality. The comms stack subscribes using `name` and writes both; nothing in
 * the bytecode reaches the network itself.
 *
 * Keeping the binding by name (not by global index) is what lets a hot-swapped
 * module re-attach to live subscriptions after its global layout changes. */
typedef struct {
  uint32_t value_path;     /* byte offset into the string blob */
  uint32_t quality_path;   /* ditto; equals value_path when no separate node */
  uint32_t name_hash;      /* FNV-1a of value_path, for fast lookup */
  uint16_t value_global;
  uint16_t quality_global;
  uint32_t reserved;
} stvm_tag_t;

typedef struct {
  uint32_t code_offset;  /* byte offset into the code blob */
  uint32_t code_size;
  uint8_t  num_params;
  uint8_t  num_locals;   /* total slots, including params */
  uint8_t  returns_value;
  uint8_t  reserved;
  uint32_t name_hash;    /* FNV-1a of the source name; for hot-swap matching */
} stvm_func_entry_t;

/* FNV-1a, used for stvm_func_entry_t::name_hash. */
static inline uint32_t stvm_hash_name(const char *s) {
  uint32_t h = 2166136261u;
  while (*s) {
    h ^= (uint8_t)*s++;
    h *= 16777619u;
  }
  return h;
}

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* STVM_BYTECODE_H */
