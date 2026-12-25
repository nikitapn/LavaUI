/* stvm interpreter core. */

#include "stvm/stvm.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* Opcode metadata (derived from the shared X-macro table)             */
/* ------------------------------------------------------------------ */

const char *stvm_reg_op_name(uint8_t op) {
  switch (op) {
#define STVM_CASE_RNAME(name, code, fmt, eff) case code: return #name;
    STVM_REG_OPCODE_TABLE(STVM_CASE_RNAME)
#undef STVM_CASE_RNAME
    default: return "???";
  }
}

stvm_reg_fmt_t stvm_reg_op_fmt(uint8_t op) {
  switch (op) {
#define STVM_CASE_RFMT(name, code, fmt, eff) case code: return fmt;
    STVM_REG_OPCODE_TABLE(STVM_CASE_RFMT)
#undef STVM_CASE_RFMT
    default: return STVM_RF_NONE;
  }
}

const char *stvm_status_str(stvm_status_t s) {
  switch (s) {
    case STVM_OK:                    return "ok";
    case STVM_HALTED:                return "halted";
    case STVM_ERR_BAD_MAGIC:         return "bad magic (not an stvm module)";
    case STVM_ERR_BAD_VERSION:       return "unsupported bytecode version";
    case STVM_ERR_TRUNCATED:         return "truncated module image";
    case STVM_ERR_BAD_OPCODE:        return "invalid opcode";
    case STVM_ERR_STACK_OVERFLOW:    return "operand stack overflow";
    case STVM_ERR_STACK_UNDERFLOW:   return "operand stack underflow";
    case STVM_ERR_CALL_DEPTH:        return "call depth exceeded";
    case STVM_ERR_BAD_FUNC:          return "invalid function index";
    case STVM_ERR_BAD_SLOT:          return "local slot out of range";
    case STVM_ERR_BAD_GLOBAL:        return "global index out of range";
    case STVM_ERR_PC_OUT_OF_RANGE:   return "pc left the code segment";
    case STVM_ERR_DIV_BY_ZERO:       return "division by zero";
    case STVM_ERR_STEP_LIMIT:        return "step limit exceeded";
    default:                         return "unknown error";
  }
}

/* ------------------------------------------------------------------ */
/* Little-endian readers (unaligned-safe: code may sit at any offset)  */
/* ------------------------------------------------------------------ */

static inline uint16_t rd_u16(const uint8_t *p) {
  return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
}
static inline int16_t rd_i16(const uint8_t *p) { return (int16_t)rd_u16(p); }
static inline uint32_t rd_u32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}
static inline float rd_f32(const uint8_t *p) {
  uint32_t bits = rd_u32(p);
  float f;
  memcpy(&f, &bits, sizeof f);
  return f;
}

/* ------------------------------------------------------------------ */
/* Module loading                                                      */
/* ------------------------------------------------------------------ */

stvm_status_t stvm_module_load(stvm_module_t *m, const void *image, size_t size) {
  const uint8_t *base = (const uint8_t *)image;

  if (size < sizeof(stvm_header_t)) return STVM_ERR_TRUNCATED;

  const stvm_header_t *h = (const stvm_header_t *)base;
  if (h->magic != STVM_MAGIC) return STVM_ERR_BAD_MAGIC;
  if (h->version != STVM_VERSION) return STVM_ERR_BAD_VERSION;
  if ((h->flags & STVM_FLAG_REGISTER) == 0) return STVM_ERR_BAD_VERSION;

  size_t off = sizeof(stvm_header_t);
  size_t func_bytes = (size_t)h->num_funcs * sizeof(stvm_func_entry_t);
  if (size < off + func_bytes) return STVM_ERR_TRUNCATED;
  const stvm_func_entry_t *funcs = (const stvm_func_entry_t *)(base + off);
  off += func_bytes;

  size_t tag_bytes = (size_t)h->num_tags * sizeof(stvm_tag_t);
  if (size < off + tag_bytes) return STVM_ERR_TRUNCATED;
  const stvm_tag_t *tags = (const stvm_tag_t *)(base + off);
  off += tag_bytes;

  if (size < off + h->code_size) return STVM_ERR_TRUNCATED;
  const uint8_t *code = base + off;
  off += h->code_size;

  size_t glob_bytes = (size_t)h->num_globals * sizeof(uint32_t);
  if (size < off + glob_bytes) return STVM_ERR_TRUNCATED;
  const uint32_t *globals = (const uint32_t *)(base + off);
  off += glob_bytes;

  if (size < off + h->strings_size) return STVM_ERR_TRUNCATED;
  const char *strings = (const char *)(base + off);

  /* Tag bindings must point at real globals and in-range strings. */
  for (uint16_t i = 0; i < h->num_tags; ++i) {
    if (tags[i].value_global >= h->num_globals) return STVM_ERR_BAD_GLOBAL;
    if (tags[i].quality_global >= h->num_globals) return STVM_ERR_BAD_GLOBAL;
    if (tags[i].value_path >= h->strings_size) return STVM_ERR_TRUNCATED;
    if (tags[i].quality_path >= h->strings_size) return STVM_ERR_TRUNCATED;
  }
  /* The blob must be NUL-terminated or path lookups could run off the end. */
  if (h->strings_size && strings[h->strings_size - 1] != 0) return STVM_ERR_TRUNCATED;

  /* Every function must point inside the code blob. Validating once here keeps
   * the hot loop free of range checks on function entry. */
  for (uint16_t i = 0; i < h->num_funcs; ++i) {
    if ((uint64_t)funcs[i].code_offset + funcs[i].code_size > h->code_size)
      return STVM_ERR_TRUNCATED;
    if (funcs[i].num_params > funcs[i].num_locals) return STVM_ERR_TRUNCATED;
  }
  if (h->num_funcs != 0 && h->entry_func >= h->num_funcs) return STVM_ERR_BAD_FUNC;

  m->header = h;
  m->funcs = funcs;
  m->tags = tags;
  m->code = code;
  m->global_init = globals;
  m->strings = strings;
  return STVM_OK;
}

const char *stvm_tag_value_path(const stvm_module_t *m, uint16_t tag) {
  return m->strings + m->tags[tag].value_path;
}

const char *stvm_tag_quality_path(const stvm_module_t *m, uint16_t tag) {
  return m->strings + m->tags[tag].quality_path;
}

int stvm_tag_find(const stvm_module_t *m, const char *value_path) {
  uint32_t want = stvm_hash_name(value_path);
  for (uint16_t i = 0; i < m->header->num_tags; ++i)
    if (m->tags[i].name_hash == want) return (int)i;
  return -1;
}

stvm_status_t stvm_tag_write(stvm_vm_t *vm, int tag, stvm_word_t value,
                             uint32_t quality) {
  if (tag < 0 || (uint32_t)tag >= vm->mod->header->num_tags) return STVM_ERR_BAD_GLOBAL;
  const stvm_tag_t *t = &vm->mod->tags[tag];
  vm->globals[t->value_global] = value;
  vm->globals[t->quality_global].u = quality;
  return STVM_OK;
}

int stvm_module_find(const stvm_module_t *m, const char *name) {
  uint32_t want = stvm_hash_name(name);
  for (uint16_t i = 0; i < m->header->num_funcs; ++i)
    if (m->funcs[i].name_hash == want) return (int)i;
  return -1;
}

/* ------------------------------------------------------------------ */
/* VM setup                                                            */
/* ------------------------------------------------------------------ */

stvm_status_t stvm_init(stvm_vm_t *vm, const stvm_module_t *mod,
                        stvm_word_t *stack, uint16_t stack_cap,
                        stvm_word_t *locals, uint16_t locals_cap,
                        stvm_frame_t *frames, uint16_t frames_cap,
                        stvm_word_t *globals, uint16_t globals_cap) {
  if (mod->header->num_globals > globals_cap) return STVM_ERR_BAD_GLOBAL;

  memset(vm, 0, sizeof *vm);
  vm->mod = mod;
  vm->stack = stack;
  vm->stack_cap = stack_cap;
  vm->locals = locals;
  vm->locals_cap = locals_cap;
  vm->frames = frames;
  vm->frames_cap = frames_cap;
  vm->globals = globals;
  vm->globals_cap = globals_cap;

  /* They follow the code, whose length is any number of bytes, so they need not
   * be aligned. */
  if (mod->header->num_globals)
    memcpy(vm->globals, mod->global_init, mod->header->num_globals * sizeof(uint32_t));

  return STVM_OK;
}

/* ------------------------------------------------------------------ */
/* Interpreter                                                         */
/* ------------------------------------------------------------------ */

/* Pushes a frame whose parameters are copied from `args` (which points into the
 * caller's register block, or into the host call stack for a top-level call). */
static stvm_status_t push_frame_reg(stvm_vm_t *vm, uint16_t func,
                                    const stvm_word_t *args, uint8_t nargs,
                                    uint8_t ret_reg) {
  const stvm_module_t *m = vm->mod;
  if (func >= m->header->num_funcs) return STVM_ERR_BAD_FUNC;
  if (vm->fp >= vm->frames_cap) return STVM_ERR_CALL_DEPTH;

  const stvm_func_entry_t *fe = &m->funcs[func];
  if (nargs != fe->num_params) return STVM_ERR_BAD_FUNC;
  if ((uint32_t)vm->locals_top + fe->num_locals > vm->locals_cap)
    return STVM_ERR_CALL_DEPTH;

  stvm_frame_t *fr = &vm->frames[vm->fp++];
  fr->ret_pc = vm->pc;
  fr->ret_func = vm->cur_func;
  fr->locals_base = vm->locals_top;
  fr->returns_value = fe->returns_value;
  fr->ret_reg = ret_reg;

  uint16_t base = vm->locals_top;
  for (uint8_t i = 0; i < fe->num_params; ++i) vm->locals[base + i] = args[i];
  for (uint8_t i = fe->num_params; i < fe->num_locals; ++i) vm->locals[base + i].u = 0;

  vm->locals_top = (uint16_t)(vm->locals_top + fe->num_locals);
  vm->cur_func = func;
  vm->pc = fe->code_offset;
  return STVM_OK;
}

/* Operand accessors. `ip` points at the first operand byte; `base` and `nloc`
 * describe the current frame's register window and are refreshed on call/return. */
#define RB(off) (code[ip + (off)])
#define RCHK(off)                                              \
  do {                                                         \
    if (RB(off) >= nloc) return STVM_ERR_BAD_SLOT;             \
  } while (0)
#define RG(off) (vm->locals[base + RB(off)])

/* dst = a <op> b, over `field` of the word union. */
#define RBINOP(field, expr)                                    \
  do {                                                         \
    if (ip + 3 > code_size) return STVM_ERR_PC_OUT_OF_RANGE;   \
    RCHK(0); RCHK(1); RCHK(2);                                 \
    stvm_word_t a = RG(1), b = RG(2);                          \
    (void)a; (void)b;                                          \
    RG(0).field = (expr);                                      \
    vm->pc = ip + 3;                                           \
  } while (0)

#define RUNOP(field, expr)                                     \
  do {                                                         \
    if (ip + 2 > code_size) return STVM_ERR_PC_OUT_OF_RANGE;   \
    RCHK(0); RCHK(1);                                          \
    stvm_word_t a = RG(1);                                     \
    (void)a;                                                   \
    RG(0).field = (expr);                                      \
    vm->pc = ip + 2;                                           \
  } while (0)

static stvm_status_t run_reg(stvm_vm_t *vm, uint16_t stop_depth) {
  const stvm_module_t *m = vm->mod;
  const uint8_t *code = m->code;
  const uint32_t code_size = m->header->code_size;

  uint16_t base = vm->frames[vm->fp - 1].locals_base;
  uint8_t nloc = m->funcs[vm->cur_func].num_locals;

  for (;;) {
    /* Counted unconditionally so --stats can report it. */
    ++vm->steps;
    if (vm->step_limit && vm->steps > vm->step_limit) return STVM_ERR_STEP_LIMIT;
    if (vm->pc >= code_size) return STVM_ERR_PC_OUT_OF_RANGE;

    uint8_t op = code[vm->pc];
    if (vm->trace && vm->trace_fn)
      vm->trace_fn(vm->user, vm->pc, op, &vm->locals[base], nloc);

    uint32_t ip = vm->pc + 1;

    switch (op) {
      case STVM_ROP_NOP:  vm->pc = ip; break;
      case STVM_ROP_HALT: vm->pc = ip; return STVM_HALTED;

      case STVM_ROP_MOV: RUNOP(u, a.u); break;

      /* -- constants -- */
      case STVM_ROP_LDI8:
        if (ip + 2 > code_size) return STVM_ERR_PC_OUT_OF_RANGE;
        RCHK(0);
        RG(0).i = (int8_t)RB(1);
        vm->pc = ip + 2;
        break;
      case STVM_ROP_LDI32:
        if (ip + 5 > code_size) return STVM_ERR_PC_OUT_OF_RANGE;
        RCHK(0);
        RG(0).u = rd_u32(code + ip + 1);
        vm->pc = ip + 5;
        break;
      case STVM_ROP_LDF:
        if (ip + 5 > code_size) return STVM_ERR_PC_OUT_OF_RANGE;
        RCHK(0);
        RG(0).f = rd_f32(code + ip + 1);
        vm->pc = ip + 5;
        break;

      /* -- globals -- */
      case STVM_ROP_GLD: {
        if (ip + 3 > code_size) return STVM_ERR_PC_OUT_OF_RANGE;
        RCHK(0);
        uint16_t g = rd_u16(code + ip + 1);
        if (g >= m->header->num_globals) return STVM_ERR_BAD_GLOBAL;
        RG(0) = vm->globals[g];
        vm->pc = ip + 3;
        break;
      }
      case STVM_ROP_GST: {
        if (ip + 3 > code_size) return STVM_ERR_PC_OUT_OF_RANGE;
        RCHK(0);
        uint16_t g = rd_u16(code + ip + 1);
        if (g >= m->header->num_globals) return STVM_ERR_BAD_GLOBAL;
        vm->globals[g] = RG(0);
        vm->pc = ip + 3;
        break;
      }

      /* -- integer arithmetic -- */
      case STVM_ROP_ADD_I: RBINOP(i, a.i + b.i); break;
      case STVM_ROP_SUB_I: RBINOP(i, a.i - b.i); break;
      case STVM_ROP_MUL_I: RBINOP(i, (int32_t)((uint32_t)a.i * (uint32_t)b.i)); break;
      case STVM_ROP_DIV_I:
        if (RG(2).i == 0) return STVM_ERR_DIV_BY_ZERO;
        RBINOP(i, b.i == -1 ? (int32_t)(0u - (uint32_t)a.i) : a.i / b.i);
        break;
      case STVM_ROP_MOD_I:
        if (RG(2).i == 0) return STVM_ERR_DIV_BY_ZERO;
        RBINOP(i, b.i == -1 ? 0 : a.i % b.i);
        break;
      case STVM_ROP_DIV_U:
        if (RG(2).u == 0) return STVM_ERR_DIV_BY_ZERO;
        RBINOP(u, a.u / b.u);
        break;
      case STVM_ROP_MOD_U:
        if (RG(2).u == 0) return STVM_ERR_DIV_BY_ZERO;
        RBINOP(u, a.u % b.u);
        break;
      case STVM_ROP_NEG_I: RUNOP(i, (int32_t)(0u - a.u)); break;

      /* -- bitwise -- */
      case STVM_ROP_AND:   RBINOP(u, a.u & b.u); break;
      case STVM_ROP_OR:    RBINOP(u, a.u | b.u); break;
      case STVM_ROP_XOR:   RBINOP(u, a.u ^ b.u); break;
      case STVM_ROP_SHL:   RBINOP(u, (b.u & 31u) ? (a.u << (b.u & 31u)) : a.u); break;
      case STVM_ROP_SHR_U: RBINOP(u, a.u >> (b.u & 31u)); break;
      case STVM_ROP_SHR_S: RBINOP(i, a.i >> (b.u & 31u)); break;

      /* -- float arithmetic -- */
      case STVM_ROP_ADD_F: RBINOP(f, a.f + b.f); break;
      case STVM_ROP_SUB_F: RBINOP(f, a.f - b.f); break;
      case STVM_ROP_MUL_F: RBINOP(f, a.f * b.f); break;
      case STVM_ROP_DIV_F: RBINOP(f, a.f / b.f); break;
      case STVM_ROP_NEG_F: RUNOP(f, -a.f); break;

      /* -- comparisons -- */
      case STVM_ROP_EQ_I: RBINOP(i, a.i == b.i); break;
      case STVM_ROP_NE_I: RBINOP(i, a.i != b.i); break;
      case STVM_ROP_LT_S: RBINOP(i, a.i <  b.i); break;
      case STVM_ROP_LE_S: RBINOP(i, a.i <= b.i); break;
      case STVM_ROP_GT_S: RBINOP(i, a.i >  b.i); break;
      case STVM_ROP_GE_S: RBINOP(i, a.i >= b.i); break;
      case STVM_ROP_LT_U: RBINOP(i, a.u <  b.u); break;
      case STVM_ROP_LE_U: RBINOP(i, a.u <= b.u); break;
      case STVM_ROP_GT_U: RBINOP(i, a.u >  b.u); break;
      case STVM_ROP_GE_U: RBINOP(i, a.u >= b.u); break;

      case STVM_ROP_EQ_F: RBINOP(i, a.f == b.f); break;
      case STVM_ROP_NE_F: RBINOP(i, a.f != b.f); break;
      case STVM_ROP_LT_F: RBINOP(i, a.f <  b.f); break;
      case STVM_ROP_LE_F: RBINOP(i, a.f <= b.f); break;
      case STVM_ROP_GT_F: RBINOP(i, a.f >  b.f); break;
      case STVM_ROP_GE_F: RBINOP(i, a.f >= b.f); break;

      /* -- conversions -- */
      case STVM_ROP_I2F:     RUNOP(f, (float)a.i); break;
      case STVM_ROP_F2I:     RUNOP(i, (int32_t)a.f); break;
      case STVM_ROP_U2F:     RUNOP(f, (float)a.u); break;
      case STVM_ROP_F2U:     RUNOP(u, (uint32_t)a.f); break;
      case STVM_ROP_MASK: {
        if (ip + 3 > code_size) return STVM_ERR_PC_OUT_OF_RANGE;
        RCHK(0); RCHK(1);
        uint8_t bits = RB(2);
        if (bits == 0 || bits >= 32) return STVM_ERR_BAD_OPCODE;
        RG(0).u = RG(1).u & (uint32_t)((1u << bits) - 1u);
        vm->pc = ip + 3;
        break;
      }
      case STVM_ROP_SEXTN: {
        if (ip + 3 > code_size) return STVM_ERR_PC_OUT_OF_RANGE;
        RCHK(0); RCHK(1);
        uint8_t bits = RB(2);
        if (bits == 0 || bits >= 32) return STVM_ERR_BAD_OPCODE;
        uint32_t sh = 32u - bits;
        RG(0).i = (int32_t)(RG(1).u << sh) >> sh;
        vm->pc = ip + 3;
        break;
      }
      case STVM_ROP_TRUNC_B: RUNOP(i, (int32_t)(a.u & 1u)); break;
      case STVM_ROP_EXT_B:   RUNOP(i, a.i ? 1 : 0); break;

      case STVM_ROP_SELECT: {
        if (ip + 4 > code_size) return STVM_ERR_PC_OUT_OF_RANGE;
        RCHK(0); RCHK(1); RCHK(2); RCHK(3);
        RG(0) = RG(3).u ? RG(1) : RG(2);
        vm->pc = ip + 4;
        break;
      }

      /* -- control flow -- */
      case STVM_ROP_JMP: {
        if (ip + 2 > code_size) return STVM_ERR_PC_OUT_OF_RANGE;
        vm->pc = (uint32_t)((int64_t)(ip + 2) + rd_i16(code + ip));
        break;
      }
      case STVM_ROP_JZ: {
        if (ip + 3 > code_size) return STVM_ERR_PC_OUT_OF_RANGE;
        RCHK(0);
        int16_t rel = rd_i16(code + ip + 1);
        vm->pc = RG(0).u ? (ip + 3) : (uint32_t)((int64_t)(ip + 3) + rel);
        break;
      }
      case STVM_ROP_JNZ: {
        if (ip + 3 > code_size) return STVM_ERR_PC_OUT_OF_RANGE;
        RCHK(0);
        int16_t rel = rd_i16(code + ip + 1);
        vm->pc = RG(0).u ? (uint32_t)((int64_t)(ip + 3) + rel) : (ip + 3);
        break;
      }

      case STVM_ROP_CALL: {
        if (ip + 4 > code_size) return STVM_ERR_PC_OUT_OF_RANGE;
        uint8_t dst = RB(0);
        uint16_t fidx = rd_u16(code + ip + 1);
        uint8_t argbase = RB(3);
        if (fidx >= m->header->num_funcs) return STVM_ERR_BAD_FUNC;
        uint8_t nargs = m->funcs[fidx].num_params;
        if (dst >= nloc) return STVM_ERR_BAD_SLOT;
        if ((uint32_t)argbase + nargs > nloc) return STVM_ERR_BAD_SLOT;

        vm->pc = ip + 4;  /* return address */
        stvm_status_t st =
            push_frame_reg(vm, fidx, &vm->locals[base + argbase], nargs, dst);
        if (st != STVM_OK) return st;
        base = vm->frames[vm->fp - 1].locals_base;
        nloc = m->funcs[vm->cur_func].num_locals;
        break;
      }

      case STVM_ROP_RET:
      case STVM_ROP_RET_V: {
        stvm_word_t rv;
        rv.u = 0;
        if (op == STVM_ROP_RET_V) {
          if (ip + 1 > code_size) return STVM_ERR_PC_OUT_OF_RANGE;
          RCHK(0);
          rv = RG(0);
        }
        if (vm->fp == 0) return STVM_ERR_STACK_UNDERFLOW;

        stvm_frame_t *fr = &vm->frames[vm->fp - 1];
        vm->locals_top = fr->locals_base;
        vm->pc = fr->ret_pc;
        vm->cur_func = fr->ret_func;
        vm->fp--;
        vm->last_result = rv;

        if (vm->fp == stop_depth) return STVM_OK;

        /* Deposit the result directly into the caller's register. */
        base = vm->frames[vm->fp - 1].locals_base;
        nloc = m->funcs[vm->cur_func].num_locals;
        if (fr->returns_value) {
          if (fr->ret_reg >= nloc) return STVM_ERR_BAD_SLOT;
          vm->locals[base + fr->ret_reg] = rv;
        }
        break;
      }

      case STVM_ROP_SYSCALL2: {
        if (ip + 3 > code_size) return STVM_ERR_PC_OUT_OF_RANGE;
        uint8_t num = RB(0);
        RCHK(1); RCHK(2);
        uint16_t sp_before = vm->sp;
        if ((uint32_t)vm->sp + 2 > vm->stack_cap) return STVM_ERR_STACK_OVERFLOW;
        vm->stack[vm->sp++] = RG(1);
        vm->stack[vm->sp++] = RG(2);
        if (vm->syscall && vm->syscall(vm->user, num, vm->stack, &vm->sp))
          return STVM_HALTED;
        if (vm->sp > sp_before) RG(1) = vm->stack[vm->sp - 1];
        vm->sp = sp_before;
        vm->pc = ip + 3;
        break;
      }

      case STVM_ROP_SYSCALL: {
        if (ip + 2 > code_size) return STVM_ERR_PC_OUT_OF_RANGE;
        uint8_t num = RB(0);
        RCHK(1);
        /* The host callback is stack-shaped, so marshal through the operand
         * stack: hand it the register as the argument, take back anything it
         * leaves behind as the result. */
        uint16_t sp_before = vm->sp;
        if (vm->sp >= vm->stack_cap) return STVM_ERR_STACK_OVERFLOW;
        vm->stack[vm->sp++] = RG(1);
        if (vm->syscall && vm->syscall(vm->user, num, vm->stack, &vm->sp))
          return STVM_HALTED;
        if (vm->sp > sp_before) RG(1) = vm->stack[vm->sp - 1];
        vm->sp = sp_before;
        vm->pc = ip + 2;
        break;
      }

      default:
        return STVM_ERR_BAD_OPCODE;
    }
  }
}

#undef RB
#undef RCHK
#undef RG
#undef RBINOP
#undef RUNOP

stvm_status_t stvm_call(stvm_vm_t *vm, int func, stvm_word_t *result) {
  if (func < 0 || (uint32_t)func >= vm->mod->header->num_funcs)
    return STVM_ERR_BAD_FUNC;

  const uint16_t depth = vm->fp;
  /* Top-level call: arguments were placed on the host call stack by the
   * embedder, since there is no caller frame to take a register block from. */
  const uint8_t nargs = vm->mod->funcs[func].num_params;
  if (vm->sp < nargs) return STVM_ERR_STACK_UNDERFLOW;
  stvm_status_t st =
      push_frame_reg(vm, (uint16_t)func, &vm->stack[vm->sp - nargs], nargs, 0);
  if (st != STVM_OK) return st;
  vm->sp = (uint16_t)(vm->sp - nargs);
  st = run_reg(vm, depth);
  if (st != STVM_OK && st != STVM_HALTED) return st;

  if (result) {
    if (!vm->mod->funcs[func].returns_value)
      result->u = 0;
    else
      *result = vm->last_result;
  }
  return st;
}

stvm_status_t stvm_run_entry(stvm_vm_t *vm) {
  if (vm->mod->header->num_funcs == 0) return STVM_ERR_BAD_FUNC;
  return stvm_call(vm, vm->mod->header->entry_func, NULL);
}
