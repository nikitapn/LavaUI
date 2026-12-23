/* stvm-run -- host-side runner for .stvm modules.
 *
 * Everything host-specific (file IO, printf syscalls, heap) lives here; the
 * interpreter in stvm.c stays freestanding.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "stvm/stvm.h"

/* Sized for the host. On a Cortex-M3 you would shrink these and place them in
 * a static .bss block -- see the memory budget table in the README. */
#define STACK_SLOTS   1024
#define LOCAL_SLOTS   4096
#define FRAME_SLOTS   256
#define GLOBAL_SLOTS  1024

static int host_syscall(void *user, uint8_t num, stvm_word_t *stack,
                        uint16_t *sp) {
  (void)user;
  switch (num) {
    case STVM_SYS_PRINT_INT:
      if (*sp < 1) return 1;
      printf("%d\n", stack[--(*sp)].i);
      return 0;
    case STVM_SYS_PRINT_REAL:
      if (*sp < 1) return 1;
      printf("%g\n", (double)stack[--(*sp)].f);
      return 0;
    case STVM_SYS_PRINT_BOOL:
      if (*sp < 1) return 1;
      printf("%s\n", stack[--(*sp)].i ? "TRUE" : "FALSE");
      return 0;
    case STVM_SYS_TICKS_MS: {
      stvm_word_t w;
      w.i = (int32_t)(clock() / (CLOCKS_PER_SEC / 1000));
      stack[(*sp)++] = w;
      return 0;
    }
    default:
      fprintf(stderr, "stvm: unknown syscall %u\n", (unsigned)num);
      return 1;
  }
}

static void trace_fn(void *user, uint32_t pc, uint8_t op, const stvm_word_t *regs,
                     uint16_t nregs) {
  (void)user;
  fprintf(stderr, "  %06u  %-8s  regs=%-3u [", pc, stvm_reg_op_name(op), nregs);
  uint16_t show = nregs > 8 ? 8 : nregs;
  for (uint16_t i = 0; i < show; ++i)
    fprintf(stderr, "%sr%u=%d", i == 0 ? "" : " ", i, regs[i].i);
  if (nregs > show) fprintf(stderr, " ...");
  fprintf(stderr, "]\n");
}

static void usage(void) {
  fprintf(stderr,
          "usage: stvm-run [options] <module.stvm>\n"
          "  --trace          dump each instruction as it executes\n"
          "  --call <name>    run this function instead of the entry PROGRAM\n"
          "  --arg <int>      push an INT/BOOL argument for --call (repeatable)\n"
          "  --argf <real>    push a REAL argument for --call (repeatable)\n"
          "  --limit <n>      abort after n instructions\n"
          "  --stats          report instruction count and elapsed time\n"
          "  --tags           list the module's external (remote) tag bindings\n"
          "  --tag P=V[:Q]    publish remote tag P: value V, StatusCode Q\n"
          "                   (Q defaults to 0 = Good; accepts 0x... hex)\n");
}

#define MAX_ARGS 16

int main(int argc, char **argv) {
  const char *path = NULL;
  const char *call_name = NULL;
  int trace = 0;
  int stats = 0;
  int list_tags = 0;
  unsigned long long limit = 0;
  const char *tag_args[32];
  int num_tag_args = 0;
  stvm_word_t call_args[MAX_ARGS];
  int num_args = 0;

  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--trace")) {
      trace = 1;
    } else if (!strcmp(argv[i], "--stats")) {
      stats = 1;
    } else if (!strcmp(argv[i], "--tags")) {
      list_tags = 1;
    } else if (!strcmp(argv[i], "--tag") && i + 1 < argc) {
      if (num_tag_args >= 32) {
        fprintf(stderr, "stvm-run: at most 32 --tag arguments\n");
        return 2;
      }
      tag_args[num_tag_args++] = argv[++i];
    } else if (!strcmp(argv[i], "--call") && i + 1 < argc) {
      call_name = argv[++i];
    } else if ((!strcmp(argv[i], "--arg") || !strcmp(argv[i], "--argf")) &&
               i + 1 < argc) {
      if (num_args >= MAX_ARGS) {
        fprintf(stderr, "stvm-run: at most %d arguments\n", MAX_ARGS);
        return 2;
      }
      if (argv[i][5] == 'f') call_args[num_args].f = (float)strtod(argv[i + 1], NULL);
      else                   call_args[num_args].i = (int32_t)strtol(argv[i + 1], NULL, 0);
      ++num_args;
      ++i;
    } else if (!strcmp(argv[i], "--limit") && i + 1 < argc) {
      limit = strtoull(argv[++i], NULL, 10);
    } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
      usage();
      return 0;
    } else if (argv[i][0] == '-') {
      fprintf(stderr, "stvm-run: unknown option '%s'\n", argv[i]);
      usage();
      return 2;
    } else {
      path = argv[i];
    }
  }
  if (!path) {
    usage();
    return 2;
  }

  FILE *f = fopen(path, "rb");
  if (!f) {
    fprintf(stderr, "stvm-run: cannot open '%s'\n", path);
    return 1;
  }
  fseek(f, 0, SEEK_END);
  long size = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (size <= 0) {
    fprintf(stderr, "stvm-run: '%s' is empty\n", path);
    fclose(f);
    return 1;
  }
  /* malloc is suitably aligned for any type, so the header and function table
   * can be read through their struct types directly. */
  void *image = malloc((size_t)size);
  if (!image || fread(image, 1, (size_t)size, f) != (size_t)size) {
    fprintf(stderr, "stvm-run: failed to read '%s'\n", path);
    fclose(f);
    free(image);
    return 1;
  }
  fclose(f);

  stvm_module_t mod;
  stvm_status_t st = stvm_module_load(&mod, image, (size_t)size);
  if (st != STVM_OK) {
    fprintf(stderr, "stvm-run: %s\n", stvm_status_str(st));
    free(image);
    return 1;
  }

  static stvm_word_t  stack[STACK_SLOTS];
  static stvm_word_t  locals[LOCAL_SLOTS];
  static stvm_frame_t frames[FRAME_SLOTS];
  static stvm_word_t  globals[GLOBAL_SLOTS];

  stvm_vm_t vm;
  st = stvm_init(&vm, &mod, stack, STACK_SLOTS, locals, LOCAL_SLOTS, frames,
                 FRAME_SLOTS, globals, GLOBAL_SLOTS);
  if (st != STVM_OK) {
    fprintf(stderr, "stvm-run: %s\n", stvm_status_str(st));
    free(image);
    return 1;
  }
  vm.syscall = host_syscall;
  vm.step_limit = limit;

  if (list_tags) {
    printf("%u external tag(s):\n", mod.header->num_tags);
    for (uint16_t t = 0; t < mod.header->num_tags; ++t)
      printf("  %-40s quality: %s\n", stvm_tag_value_path(&mod, t),
             stvm_tag_quality_path(&mod, t));
  }

  /* Publish tag values the way a comms stack would, before the scan starts. */
  for (int a = 0; a < num_tag_args; ++a) {
    char buf[256];
    snprintf(buf, sizeof buf, "%s", tag_args[a]);
    char *eq = strchr(buf, '=');
    if (!eq) {
      fprintf(stderr, "stvm-run: --tag needs PATH=VALUE[:QUALITY]\n");
      free(image);
      return 2;
    }
    *eq = 0;
    char *vtext = eq + 1;
    uint32_t quality = STVM_Q_GOOD;
    char *colon = strrchr(vtext, ':');
    if (colon) {
      *colon = 0;
      quality = (uint32_t)strtoul(colon + 1, NULL, 0);
    }
    int t = stvm_tag_find(&mod, buf);
    if (t < 0) {
      fprintf(stderr, "stvm-run: no external tag '%s'\n", buf);
      free(image);
      return 1;
    }
    stvm_word_t w;
    /* A '.' anywhere means the tag is REAL; otherwise take it as an integer. */
    if (strchr(vtext, '.')) w.f = (float)strtod(vtext, NULL);
    else                    w.i = (int32_t)strtol(vtext, NULL, 0);
    stvm_tag_write(&vm, t, w, quality);
  }
  vm.trace = trace;
  vm.trace_fn = trace_fn;

  int rc = 0;
  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);

  if (call_name) {
    int idx = stvm_module_find(&mod, call_name);
    if (idx < 0) {
      fprintf(stderr, "stvm-run: no function named '%s'\n", call_name);
      free(image);
      return 1;
    }
    if (mod.funcs[idx].num_params != num_args) {
      fprintf(stderr, "stvm-run: '%s' takes %u argument(s), %d given (use --arg/--argf)\n",
              call_name, mod.funcs[idx].num_params, num_args);
      free(image);
      return 1;
    }
    /* Arguments go on the operand stack left to right; the callee's prologue
     * moves them into local slots 0..n-1. */
    for (int i = 0; i < num_args; ++i) vm.stack[vm.sp++] = call_args[i];

    stvm_word_t result;
    st = stvm_call(&vm, idx, &result);
    if (st == STVM_OK || st == STVM_HALTED) {
      if (mod.funcs[idx].returns_value) printf("=> %d (0x%08x)\n", result.i, result.u);
    }
  } else {
    st = stvm_run_entry(&vm);
  }

  clock_gettime(CLOCK_MONOTONIC, &t1);

  if (st != STVM_OK && st != STVM_HALTED) {
    fprintf(stderr, "stvm-run: runtime error at pc=%u in func %u: %s\n", vm.pc,
            (unsigned)vm.cur_func, stvm_status_str(st));
    rc = 1;
  }

  if (stats) {
    double ms = (double)(t1.tv_sec - t0.tv_sec) * 1e3 +
                (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    fprintf(stderr, "instructions=%llu time_ms=%.3f ns_per_insn=%.2f\n",
            (unsigned long long)vm.steps, ms,
            vm.steps ? ms * 1e6 / (double)vm.steps : 0.0);
  }

  free(image);
  return rc;
}
