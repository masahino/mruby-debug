/*
** mrb_debug.c - Debug class
**
** Copyright (c) masahino 2022
**
** See Copyright Notice in LICENSE
*/

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "mruby.h"
#include "mruby/array.h"
#include "mruby/class.h"
#include "mruby/data.h"
#include "mruby/irep.h"
#include "mruby/hash.h"
#include "mruby/opcode.h"
#include "mruby/proc.h"
#include "mruby/string.h"
#include "mruby/variable.h"
#include "mruby/debug.h"
#include "mrb_debug.h"

const char *prev_filename = NULL;
const char *filename = NULL;
const char *bp_filename = NULL;
int32_t prev_line = -1;
int32_t bp_ciidx = 999;
int32_t line = -1;
int32_t bp_line = -1;
mrb_callinfo *bp_ci = NULL;
static ptrdiff_t prev_depth = 0;      /* call depth at the previous instruction */
static mrb_bool line_resumed = FALSE; /* back in the middle of a line after a call */

/* Instance variable table structure */
typedef struct iv_tbl {
  int size, alloc;
  mrb_value *ptr;
} iv_tbl;

#define IV_DELETED (1UL<<31)
#define IV_KEY_P(k) (((k)&~((uint32_t)IV_DELETED))!=0)

static int
local_size(const struct mrb_irep *irep){
    return irep->nlocals;
}

#if defined(__GNUC__) || defined(__clang__)
#define MRB_DEBUG_USED __attribute__((used))
#else
#define MRB_DEBUG_USED
#endif

/* Local variable scopes visible from the running code, from the innermost one outward:
   the running proc, then the procs it was defined in (blocks) up to the enclosing method. */
typedef struct {
  const mrb_callinfo *ci;
  const struct RProc *proc;
  struct REnv *env;
  mrb_bool started;
  const struct mrb_irep *irep;
  mrb_value *stack;
  int nlocals;
  int bidx;         /* register of the block argument of the frame, see debug_irep_bidx() */
  mrb_bool shifted; /* irep->lv lost the empty block slot, see debug_lv_shifted() */
} debug_scope;

/* The register of the block argument of a frame running irep: [self, args..., keywords, block].
   Taken from the aspec of the leading OP_ENTER like vm_op_enter() does, because ci->n is the
   number of arguments of the call until OP_ENTER has run. Without OP_ENTER there are no arguments. */
static int
debug_irep_bidx(const struct mrb_irep *irep)
{
  uint32_t a;
  int len, kd;

  if (irep->ilen < 4 || irep->iseq[0] != OP_ENTER) {
    return 1;
  }
  a = ((uint32_t)irep->iseq[1] << 16) | ((uint32_t)irep->iseq[2] << 8) | (uint32_t)irep->iseq[3];
  len = MRB_ASPEC_REQ(a) + MRB_ASPEC_OPT(a) + MRB_ASPEC_REST(a) + MRB_ASPEC_POST(a);
  kd = (MRB_ASPEC_KEY(a) > 0 || MRB_ASPEC_KDICT(a)) ? 1 : 0;
  return len + kd + 1;
}

/* TEMPORARY WORKAROUND for mruby 4.1.0-rc2 (still present in master): the C struct dump of
   mruby-compiler (mrbc -S, used for the gem_init.c of every gem) drops the empty-named
   placeholder that the code generator puts in irep->lv for the block slot, so lv[i] no longer
   is the variable of register i + 1 after that slot. The binary dump and a runtime compile keep
   it. A shifted lv is told apart by a name at the block slot's position together with the
   zero padding at its end. Only the block slot is restored, other placeholders (destructuring
   block parameters) are not. Remove when mruby is fixed. */
static mrb_bool
debug_lv_shifted(const debug_scope *scope)
{
  const struct mrb_irep *irep = scope->irep;
  int bidx = scope->bidx;

  if (bidx < 1 || irep->nlocals < 3 || bidx > irep->nlocals - 2) {
    return FALSE;
  }
  return irep->lv[bidx - 1] != 0 && irep->lv[irep->nlocals - 2] == 0;
}

/* The register of the i-th entry of irep->lv */
static int
debug_scope_reg(const debug_scope *scope, int i)
{
  if (scope->shifted && i + 1 >= scope->bidx) {
    return i + 2;
  }
  return i + 1;
}

static void
debug_scope_init(debug_scope *scope, const mrb_callinfo *ci)
{
  scope->ci = ci;
  scope->proc = ci->proc;
  scope->env = NULL;
  scope->started = FALSE;
  scope->irep = NULL;
  scope->stack = NULL;
  scope->nlocals = 0;
}

/* Moves to the next scope that has local variables. Returns FALSE at the end of the chain. */
static mrb_bool
debug_scope_next(mrb_state *mrb, debug_scope *scope)
{
  for (;;) {
    if (scope->started) {
      /* A proc without env captures nothing from outside: the body of a def, or a block
         that references no outer variable. MRB_PROC_SCOPE_P is not used here because
         define_method also marks the block it receives as SCOPE, although that block is
         still a closure whose env and upper must be followed. */
      if (scope->proc == NULL || MRB_PROC_ENV(scope->proc) == NULL || scope->proc->upper == NULL) {
        return FALSE;
      }
      scope->env = MRB_PROC_ENV(scope->proc);
      scope->proc = scope->proc->upper;
    }
    if (scope->proc == NULL || MRB_PROC_CFUNC_P(scope->proc)) {
      return FALSE;
    }
    scope->irep = scope->proc->body.irep;
    if (!scope->started) {
      scope->stack = scope->ci->stack;
      scope->nlocals = local_size(scope->irep);
    } else {
      /* the values of an outer scope live in the env captured by the inner proc */
      if (scope->env == NULL) {
        return FALSE;
      }
      scope->stack = scope->env->stack;
      scope->nlocals = (int)MRB_ENV_LEN(scope->env);
      if (scope->nlocals > local_size(scope->irep)) {
        scope->nlocals = local_size(scope->irep);
      }
    }
    scope->bidx = debug_irep_bidx(scope->irep);
    scope->started = TRUE;
    if (scope->irep->lv != NULL) {
      scope->shifted = debug_lv_shifted(scope);
      return TRUE;
    }
  }
}

static mrb_bool
debug_sym_seen(mrb_state *mrb, mrb_value seen, mrb_sym sym)
{
  mrb_int i;

  for (i = 0; i < RARRAY_LEN(seen); i++) {
    if (mrb_symbol(mrb_ary_ref(mrb, seen, i)) == sym) {
      return TRUE;
    }
  }
  return FALSE;
}

volatile int
md_strcmp(const char *s1, const char *s2)
{
  return strcmp(s1, s2);
}

static mrb_int
mrb_debug_get_callinfosize(mrb_state *mrb)
{
  mrb_int len = 0;
  mrb_callinfo *ci;
  mrb_int ciidx;
  int i;
  int lineno = -1;

  ciidx = mrb->c->ci - mrb->c->cibase;

  for (i = ciidx; i >= 0; i--) {
    ci = &mrb->c->cibase[i];
    if (ci->proc == NULL || MRB_PROC_CFUNC_P(ci->proc)) {
      continue;
    } else {
      const mrb_irep *irep = ci->proc->body.irep;
      const mrb_code *pc;

      if (mrb->c->cibase[i].pc) {
        pc = mrb->c->cibase[i].pc;
      } else if (i+1 <= ciidx) {
        pc = mrb->c->cibase[i+1].pc - 1;
      } else {
        pc = ci->pc; //continue;
      }
      lineno = mrb_debug_get_line(mrb, irep, pc - irep->iseq);
    }
    if (lineno == -1) {
      continue;
    }
    len++;
  }
  return len;
}

void
mrb_break(mrb_state *mrb)
{
  bp_filename = filename;
  bp_line = line;
  bp_ci = mrb->c->ci;
  bp_ciidx = mrb_debug_get_callinfosize(mrb);
}

volatile int
mrb_check_next(mrb_state *mrb)
{
  if (filename == NULL || (bp_filename == filename && bp_line == line)) {
    return 0;
  }
  // if ((intptr_t)(bp_ci) < (intptr_t)(mrb->c->ci)) {
  if (mrb_debug_get_callinfosize(mrb) > bp_ciidx) {
    return 0;
  }
  bp_ci = NULL;
  bp_filename = NULL;
  bp_line = -1;
  bp_ciidx = 999;
  return 1;
}

volatile int
mrb_check_stepout(mrb_state *mrb)
{
  if (filename == NULL || (bp_filename == filename && bp_line == line)) {
    return 0;
  }
  if (bp_ciidx <= mrb_debug_get_callinfosize(mrb)) {
    return 0;
  }
  bp_ci = NULL;
  bp_filename = NULL;
  bp_line = -1;
  bp_ciidx = 999;
  return 1;
}

#define MRB_DEBUG_NOP do {} while (0)
/* dummy function for fnuctionBreakpoint */
/* The DAP proxy sets its breakpoints by the line offset in this function: keep the lines as they
   are. A resumed line returns before "1", where the Ruby breakpoints are, so that a line which
   calls a Ruby method stops only once. */
void mrb_debug_breakpoint_function(struct mrb_state *mrb) {
  MRB_DEBUG_NOP;
  MRB_DEBUG_NOP; // n
  MRB_DEBUG_NOP; if (line_resumed) return; // s
  MRB_DEBUG_NOP; // 1
  MRB_DEBUG_NOP; // 2
  MRB_DEBUG_NOP; // 3
  MRB_DEBUG_NOP; // 4
  MRB_DEBUG_NOP; // 5
  MRB_DEBUG_NOP; // 6
  MRB_DEBUG_NOP; // 7
  MRB_DEBUG_NOP; // 8
  MRB_DEBUG_NOP; // 9
  MRB_DEBUG_NOP; // 10
  return;
}

/*
 * Step from a Ruby line into the C function it calls.
 *
 * The DAP proxy arms this when the user steps into a line. While armed, the hook looks at each
 * instruction of the same line; when it is a method call that resolves to a C function, the target
 * is recorded and mrb_debug_cfunc_function() is called. The proxy breaks there, reads the target
 * through mrb_debug_get_cfunc_target() and runs on to the C function itself. A new line disarms:
 * the proxy has already stopped there at mrb_debug_breakpoint_function().
 */
static mrb_bool cfunc_step_armed = FALSE;
static void *cfunc_target_addr = NULL;
static char cfunc_target_label[BUF_SIZE] = "";

/* dummy function for functionBreakpoint: the next instruction calls a C function */
void mrb_debug_cfunc_function(struct mrb_state *mrb) {
  MRB_DEBUG_NOP;
  MRB_DEBUG_NOP; // n
  MRB_DEBUG_NOP; // s
  return;
}

static mrb_value
mrb_debug_arm_cfunc_step_m(mrb_state *mrb, mrb_value self) {
  cfunc_step_armed = TRUE;
  cfunc_target_addr = NULL;
  cfunc_target_label[0] = '\0';
  return mrb_nil_value();
}

/* [label, "0xADDRESS"] of the C function found since the last arm, or nil */
static mrb_value
mrb_debug_cfunc_target_m(mrb_state *mrb, mrb_value self) {
  mrb_value ary;
  char addr[32];

  if (cfunc_target_addr == NULL) {
    return mrb_nil_value();
  }
  snprintf(addr, sizeof(addr), "0x%llx", (unsigned long long)(uintptr_t)cfunc_target_addr);
  ary = mrb_ary_new_capa(mrb, 2);
  mrb_ary_push(mrb, ary, mrb_str_new_cstr(mrb, cfunc_target_label));
  mrb_ary_push(mrb, ary, mrb_str_new_cstr(mrb, addr));
  return ary;
}

/* Not called from C: the DAP proxy calls these by name from lldb. */
MRB_DEBUG_USED static void
mrb_debug_arm_cfunc_step(struct mrb_state *mrb) {
  mrb_debug_arm_cfunc_step_m(mrb, mrb_nil_value());
}

/* a Ruby array literal, like the other helpers the proxy reads: ["Class#method","0xADDRESS"] or [] */
MRB_DEBUG_USED static const char *
mrb_debug_get_cfunc_target(struct mrb_state *mrb) {
  static char buf[BUF_SIZE + 64];
  char *p;

  if (cfunc_target_addr == NULL) {
    return "[]";
  }
  snprintf(buf, sizeof(buf), "[\"%s\",\"0x%llx\"]", cfunc_target_label,
           (unsigned long long)(uintptr_t)cfunc_target_addr);
  for (p = buf; *p; p++) {
    if (*p == '\\') {
      *p = '?';
    }
  }
  return buf;
}

/* The operands of a method call instruction, EXT1-3 widened. Returns FALSE for any other instruction.
   mrb_decode_insn() is not used: on mruby 4.1 it lives in the compiler gem, which may be absent. */
static mrb_bool
debug_decode_send(const mrb_code *pc, uint32_t *a, uint32_t *b, uint32_t *c, mrb_bool *self_send) {
  mrb_bool wide_a = FALSE, wide_b = FALSE, has_c = FALSE;
  uint8_t op = *pc++;

  if (op == OP_EXT1) { wide_a = TRUE; op = *pc++; }
  else if (op == OP_EXT2) { wide_b = TRUE; op = *pc++; }
  else if (op == OP_EXT3) { wide_a = wide_b = TRUE; op = *pc++; }

  /* SSEND*: the receiver is self (R[0]); R[a] only takes the result. SEND*: the receiver is R[a]. */
  *self_send = FALSE;
  switch (op) {
  case OP_SEND: case OP_SENDB:
    has_c = TRUE;
    break;
  case OP_SSEND: case OP_SSENDB:
    has_c = TRUE;
    *self_send = TRUE;
    break;
#if MRUBY_RELEASE_MAJOR >= 4
  case OP_SEND0:
    break;
  case OP_SSEND0:
    *self_send = TRUE;
    break;
#endif
  default:
    return FALSE;
  }
  if (wide_a) { *a = PEEK_S(pc); pc += 2; } else { *a = PEEK_B(pc); pc += 1; }
  if (wide_b) { *b = PEEK_S(pc); pc += 2; } else { *b = PEEK_B(pc); pc += 1; }
  *c = has_c ? PEEK_B(pc) : 0;
  return TRUE;
}

/* the C function that method `mid` of `recv` is, or NULL */
static void *
debug_cfunc_of(mrb_state *mrb, mrb_value recv, mrb_sym mid, struct RClass **owner) {
  struct RClass *cls = mrb_class(mrb, recv);
  mrb_method_t m = mrb_method_search_vm(mrb, &cls, mid);

  if (MRB_METHOD_UNDEF_P(m) || !MRB_METHOD_CFUNC_P(m)) {
    return NULL;
  }
  *owner = cls;
  return (void*)MRB_METHOD_CFUNC(m);
}

static void
debug_check_cfunc_step(mrb_state *mrb, const mrb_irep *irep, const mrb_code *pc, mrb_value *regs) {
  uint32_t a, b, c;
  mrb_sym mid;
  mrb_value recv;
  struct RClass *owner = NULL;
  void *func;
  const char *mname, *cname;

  mrb_bool self_send;

  if (!debug_decode_send(pc, &a, &b, &c, &self_send)) {
    return;
  }
  if (b >= irep->slen) {
    return;
  }
  mid = irep->syms[b];
  recv = self_send ? regs[0] : regs[a];
  func = debug_cfunc_of(mrb, recv, mid, &owner);
  if (func == NULL) {
    return;
  }
  if (func == (void*)mrb_debug_arm_cfunc_step_m || func == (void*)mrb_debug_cfunc_target_m) {
    return;
  }
  mname = mrb_sym_name(mrb, mid);
  /* send(:name, ...) is itself a C function; the call that matters is the one it makes */
  if (mname != NULL && (c & 0x0f) > 0 &&
      (strcmp(mname, "send") == 0 || strcmp(mname, "__send__") == 0 || strcmp(mname, "public_send") == 0)) {
    mrb_value name = regs[a + 1];
    mrb_sym inner = 0;
    /* a call with a splat (send(h, *args)) passes all arguments as one array in R[a+1] */
    if ((c & 0x0f) == 15) {
      if (!mrb_array_p(name) || RARRAY_LEN(name) == 0) {
        name = mrb_nil_value();
      }
      else {
        name = RARRAY_PTR(name)[0];
      }
    }
    if (mrb_symbol_p(name)) {
      inner = mrb_symbol(name);
    }
    else if (mrb_string_p(name)) {
      inner = mrb_intern_str(mrb, name);
    }
    if (inner != 0) {
      struct RClass *inner_owner = NULL;
      void *inner_func = debug_cfunc_of(mrb, recv, inner, &inner_owner);
      if (inner_func == NULL) {
        return; /* a Ruby method: the next line of it is where the proxy stops */
      }
      func = inner_func;
      owner = inner_owner;
      mname = mrb_sym_name(mrb, inner);
    }
  }
  cname = mrb_class_name(mrb, owner);
  snprintf(cfunc_target_label, sizeof(cfunc_target_label), "%s#%s",
           cname ? cname : "?", mname ? mname : "?");
  cfunc_target_addr = func;
  cfunc_step_armed = FALSE;
  mrb_debug_cfunc_function(mrb);
}

static void mrb_debug_code_fetch(mrb_state *mrb, const mrb_irep *irep,
                                 const mrb_code *pc, mrb_value *regs) {
  ptrdiff_t depth = mrb->c->ci - mrb->c->cibase;
  mrb_bool returned = depth < prev_depth;

  prev_depth = depth;
  filename = mrb_debug_get_filename(mrb, irep, pc - irep->iseq);
  if (filename == NULL) {
    if (cfunc_step_armed) debug_check_cfunc_step(mrb, irep, pc, regs);
    return;
  }
  line = mrb_debug_get_line(mrb, irep, pc - irep->iseq);
  if (line == -1) {
    if (cfunc_step_armed) debug_check_cfunc_step(mrb, irep, pc, regs);
    return;
  }
//  fprintf(stderr, "%s:%d\n", filename, line);
  if (prev_filename == filename && prev_line == line) {
    if (cfunc_step_armed) debug_check_cfunc_step(mrb, irep, pc, regs);
    return;
  }
  cfunc_step_armed = FALSE; /* a new line: the proxy stops here, not in a C function */
  /* After a return, the line goes on if the instruction before this one belongs to it too. */
  line_resumed = returned && pc > irep->iseq &&
                 mrb_debug_get_line(mrb, irep, pc - irep->iseq - 1) == line;
  mrb_debug_breakpoint_function(mrb);
  prev_filename = filename;
  prev_line = line;
}
/* The variables visible from the frame ci. The frame is the running one for the debugger,
   and the caller of the C function for Debug.local_variables. */
static const char *
debug_get_local_variables_ci(struct mrb_state* mrb, const mrb_callinfo *ci) {
  mrb_value locals;
  const char *symname;
  char *locals_cstr;

  mrb_value seen;
  debug_scope scope;
  int i = 0;
  int local_len = 0;

  if(mrb == NULL){
    return "[]";
  }
  mrb->code_fetch_hook = NULL;

  locals = mrb_ary_new(mrb);
  seen = mrb_ary_new(mrb);
  debug_scope_init(&scope, ci);
  while (debug_scope_next(mrb, &scope)) {
    local_len = scope.nlocals;
    for (i = 0; i + 1 < local_len; i++) {
      mrb_sym sym = scope.irep->lv[i];
      if (!sym) {
        continue;
      }
      symname = mrb_sym2name(mrb, sym);
      /* 4.0.0 keeps the placeholder of the block slot as an empty name */
      if (symname[0] == '\0' || strcmp(symname, "*") == 0 || strcmp(symname, "&") == 0 ) {
        continue;
      }
      /* a variable of the inner scope hides the one of the same name outside */
      if (debug_sym_seen(mrb, seen, sym)) {
        continue;
      }
      mrb_ary_push(mrb, seen, mrb_symbol_value(sym));
      mrb_ary_push(mrb, locals, mrb_sym_str(mrb, sym));
    }
  }
  locals_cstr = mrb_str_to_cstr(mrb, mrb_funcall(mrb, locals, "inspect", 0));
  mrb->code_fetch_hook = mrb_debug_code_fetch;
  return locals_cstr;
}

/* Not called from C: the DAP proxy calls it by name from lldb for the running frame, so it has to be
   emitted although it is static. */
MRB_DEBUG_USED static const char *
mrb_debug_get_local_variables(struct mrb_state* mrb) {
  return debug_get_local_variables_ci(mrb, mrb->c->ci);
}

static const char *
debug_get_local_variable_ci(struct mrb_state* mrb, const mrb_callinfo *ci, const char* symname) {
  mrb_value var;
  mrb_sym sym2 = mrb_intern_cstr(mrb, symname);

  char *locals_cstr;

  debug_scope scope;
  mrb_bool found = FALSE;
  int i = 0;
  int local_len = 0;

  if(mrb == NULL){
    return "{}";
  }

  mrb->code_fetch_hook = NULL;

  var = mrb_hash_new(mrb);
  debug_scope_init(&scope, ci);
  while (!found && debug_scope_next(mrb, &scope)) {
    local_len = scope.nlocals;
    for (i = 0; i + 1 < local_len; i++) {
      uint16_t reg = debug_scope_reg(&scope, i);
      mrb_sym sym = scope.irep->lv[i];
      if (!sym) {
        continue;
      }
      if (sym == sym2) {
        mrb_value v2 = scope.stack[reg];
        const char *v2_classname = mrb_obj_classname(mrb, v2);
        mrb_hash_set(mrb, var, mrb_str_new_cstr(mrb, "name"), mrb_sym_str(mrb, sym));
        mrb_value v2_value = mrb_funcall(mrb, v2, "inspect", 0);

        mrb_hash_set(mrb, var, mrb_str_new_cstr(mrb, "value"), v2_value);
        mrb_hash_set(mrb, var, mrb_str_new_cstr(mrb, "type"), mrb_str_new_cstr(mrb, v2_classname));
        found = TRUE;
        break;
      }
    }
  }
  locals_cstr = mrb_str_to_cstr(mrb, mrb_funcall(mrb, var, "inspect", 0));
  mrb->code_fetch_hook = mrb_debug_code_fetch;
  return locals_cstr;
}

MRB_DEBUG_USED static const char *
mrb_debug_get_local_variable(struct mrb_state* mrb, const char* symname) {
  return debug_get_local_variable_ci(mrb, mrb->c->ci, symname);
}

/* The call stack of the Ruby code, walked the way mruby's own backtrace does it (src/backtrace.c),
   from the innermost frame outward. A Ruby frame is where its saved pc points; a method written in C
   has a name and no location. Only the running context (not the fiber that resumed it) is walked. */
typedef struct {
  const mrb_callinfo *ci;
  const char *file; /* NULL: no source */
  int32_t line;
} debug_frame;

/* Counts the frames from top down and gives the n-th one (0 is top). The position of top is
   top_file/top_line when top_file is given (the line being run), else it comes from its saved pc. */
static mrb_int
debug_walk_frames(mrb_state *mrb, const mrb_callinfo *top, const char *top_file, int32_t top_line,
                  mrb_int n, debug_frame *found)
{
  mrb_int count = 0;
  ptrdiff_t i;

  for (i = top - mrb->c->cibase; i >= 0; i--) {
    const mrb_callinfo *ci = &mrb->c->cibase[i];
    debug_frame frame = { ci, NULL, -1 };

    if (ci->proc != NULL && !MRB_PROC_CFUNC_P(ci->proc)) {
      const mrb_irep *irep = ci->proc->body.irep;

      if (irep == NULL) continue;
      if (ci == top && top_file != NULL) {
        frame.file = top_file;
        frame.line = top_line;
      }
      else if (ci->pc != NULL && ci->pc > irep->iseq) {
        ptrdiff_t idx = ci->pc - irep->iseq - 1;
        frame.file = mrb_debug_get_filename(mrb, irep, idx);
        frame.line = mrb_debug_get_line(mrb, irep, idx);
      }
      else {
        continue;
      }
      if (frame.file == NULL || frame.line < 0) {
        frame.file = NULL;
        frame.line = -1;
      }
    }
    else if (ci->mid == 0) {
      continue;
    }
    if (count == n && found != NULL) *found = frame;
    count++;
  }
  return count;
}

/* "Class#method", "Module.method", "block in ...", "(top)" */
static void
debug_frame_label(mrb_state *mrb, const mrb_callinfo *ci, char *buf, size_t size)
{
  mrb_bool block = ci->proc != NULL && !MRB_PROC_CFUNC_P(ci->proc) && !MRB_PROC_STRICT_P(ci->proc);
  mrb_value self;
  struct RClass *cls;
  const char *cname;
  const char *mname;
  const char *sep = "#";
  size_t len;

  if (ci->mid == 0) {
    snprintf(buf, size, "%s", ci == mrb->c->cibase ? "(top)" : "(block)");
    return;
  }
  self = ci->stack[0];
  if (mrb_type(self) == MRB_TT_CLASS || mrb_type(self) == MRB_TT_MODULE) {
    cls = mrb_class_ptr(self);
    sep = ".";
  }
  else {
    cls = mrb_obj_class(mrb, self);
  }
  /* the class name first: the name of a short symbol lives in a buffer that is reused */
  cname = mrb_class_name(mrb, cls);
  len = (size_t)snprintf(buf, size, "%s%s%s", block ? "block in " : "", cname ? cname : "?", sep);
  mname = mrb_sym_name(mrb, ci->mid);
  if (len < size) snprintf(buf + len, size - len, "%s", mname ? mname : "?");
}

/* appends text to buf as the inside of a double quoted string */
static size_t
debug_append_quoted(char *buf, size_t size, size_t len, const char *text)
{
  for (; *text != '\0' && len + 3 < size; text++) {
    if (*text == '"' || *text == '\\') buf[len++] = '\\';
    buf[len++] = *text;
  }
  buf[len] = '\0';
  return len;
}

/* ["label","file","line"] of the n-th frame (file and line are empty without source), or NULL.
   One frame per call: lldb cuts a long string. */
static const char *
debug_frame_text(mrb_state *mrb, const mrb_callinfo *top, const char *top_file, int32_t top_line, mrb_int n)
{
  static char text[BUF_SIZE * 3];
  char label[BUF_SIZE];
  char number[16] = "";
  debug_frame frame = { NULL, NULL, -1 };
  size_t len;
  int ai;

  if (n < 0 || debug_walk_frames(mrb, top, top_file, top_line, n, &frame) <= n) return NULL;

  ai = mrb_gc_arena_save(mrb);
  debug_frame_label(mrb, frame.ci, label, sizeof(label));
  mrb_gc_arena_restore(mrb, ai);
  if (frame.file != NULL) snprintf(number, sizeof(number), "%d", (int)frame.line);

  len = (size_t)snprintf(text, sizeof(text), "[\"");
  len = debug_append_quoted(text, sizeof(text), len, label);
  len += (size_t)snprintf(text + len, sizeof(text) - len, "\",\"");
  len = debug_append_quoted(text, sizeof(text) - 32, len, frame.file != NULL ? frame.file : "");
  snprintf(text + len, sizeof(text) - len, "\",\"%s\"]", number);
  return text;
}

/* for the debugger, while it is stopped at a Ruby line */
MRB_DEBUG_USED static mrb_int
mrb_debug_get_frame_count(struct mrb_state *mrb) {
  return debug_walk_frames(mrb, mrb->c->ci, filename, line, -1, NULL);
}

MRB_DEBUG_USED static const char *
mrb_debug_get_frame(struct mrb_state *mrb, mrb_int n) {
  const char *text = debug_frame_text(mrb, mrb->c->ci, filename, line, n);
  return text != NULL ? text : "[]";
}

/* the same from Ruby: the frames of the code that calls them */
static mrb_value
mrb_debug_frame_count_m(mrb_state *mrb, mrb_value self)
{
  return mrb_fixnum_value(debug_walk_frames(mrb, mrb->c->ci - 1, NULL, -1, -1, NULL));
}

static mrb_value
mrb_debug_frame_m(mrb_state *mrb, mrb_value self)
{
  mrb_int n;
  const char *text;

  mrb_get_args(mrb, "i", &n);
  text = debug_frame_text(mrb, mrb->c->ci - 1, NULL, -1, n);
  return text != NULL ? mrb_str_new_cstr(mrb, text) : mrb_nil_value();
}

static const char *
mrb_debug_get_variables_all(struct mrb_state *mrb, iv_tbl *t) {
  mrb_value vars;
  int i;

  if (t == NULL || t->alloc == 0 || t->size == 0) {
    return "[]";
  }

  vars = mrb_ary_new(mrb);

  mrb_sym *keys = (mrb_sym*)&t->ptr[t->alloc];
  mrb_value *vals = t->ptr;
  for (i = 0; i < t->alloc; i++) {
    if (IV_KEY_P(keys[i])) {
      mrb_value tmp_v = mrb_hash_new(mrb);
      mrb_hash_set(mrb, tmp_v, mrb_str_new_cstr(mrb, "name"), mrb_sym_str(mrb, keys[i]));
      if (mrb_nil_p(vals[i]) || mrb_true_p(vals[i]) || mrb_false_p(vals[i]) || mrb_string_p(vals[i]) || mrb_fixnum_p(vals[i])) {
        mrb_hash_set(mrb, tmp_v, mrb_str_new_cstr(mrb, "value"), mrb_funcall(mrb, vals[i], "inspect", 0));
      } else {
        mrb_hash_set(mrb, tmp_v, mrb_str_new_cstr(mrb, "value"), mrb_any_to_s(mrb, vals[i]));
      }
      const char *v2_classname = mrb_obj_classname(mrb, vals[i]);
      mrb_hash_set(mrb, tmp_v, mrb_str_new_cstr(mrb, "type"), mrb_str_new_cstr(mrb, v2_classname));
      mrb_ary_push(mrb, vars, tmp_v);
    }
  }
  return mrb_str_to_cstr(mrb, mrb_funcall(mrb, vars, "inspect", 0));
}

static const char *
mrb_debug_get_variables(struct mrb_state *mrb, iv_tbl *t) {
  mrb_value vars;
  int i;

  if (t == NULL || t->alloc == 0 || t->size == 0) {
    return "[]";
  }

  vars = mrb_ary_new(mrb);

  mrb_sym *keys = (mrb_sym*)&t->ptr[t->alloc];
  for (i = 0; i < t->alloc; i++) {
    if (IV_KEY_P(keys[i])) {
      mrb_ary_push(mrb, vars, mrb_sym_str(mrb, keys[i]));
    }
  }
  return mrb_str_to_cstr(mrb, mrb_funcall(mrb, vars, "inspect", 0));
}

static const char *
mrb_debug_get_variable(struct mrb_state *mrb, iv_tbl *t, const char *symname) {
  mrb_value var;
  mrb_sym sym2 = mrb_intern_cstr(mrb, symname);
  int i;

  if (t == NULL || t->alloc == 0 || t->size == 0) {
    return "[]";
  }

  var = mrb_hash_new(mrb);

  mrb_sym *keys = (mrb_sym*)&t->ptr[t->alloc];
  mrb_value *vals = t->ptr;
  for (i = 0; i < t->alloc; i++) {
    if (IV_KEY_P(keys[i])) {
      if (keys[i] == sym2) {
        mrb_hash_set(mrb, var, mrb_str_new_cstr(mrb, "name"), mrb_sym_str(mrb, keys[i]));
        if (mrb_nil_p(vals[i]) || mrb_true_p(vals[i]) || mrb_false_p(vals[i]) || mrb_string_p(vals[i]) || mrb_fixnum_p(vals[i])) {
          mrb_hash_set(mrb, var, mrb_str_new_cstr(mrb, "value"), mrb_funcall(mrb, vals[i], "inspect", 0));
        } else {
          mrb_hash_set(mrb, var, mrb_str_new_cstr(mrb, "value"), mrb_any_to_s(mrb, vals[i]));
        }
        const char *v2_classname = mrb_obj_classname(mrb, vals[i]);
        mrb_hash_set(mrb, var, mrb_str_new_cstr(mrb, "type"), mrb_str_new_cstr(mrb, v2_classname));
      }
    }
  }
  return mrb_str_to_cstr(mrb, mrb_funcall(mrb, var, "inspect", 0));
}

static const char *
mrb_debug_get_global_variables(struct mrb_state* mrb) {
  const char *vars_cstr;
  iv_tbl *t;

  if(mrb == NULL){
    return "[]";
  }
  t = mrb->globals;

  mrb->code_fetch_hook = NULL;
  vars_cstr = mrb_debug_get_variables(mrb, t);
  mrb->code_fetch_hook = mrb_debug_code_fetch;

  return vars_cstr;
}

static const char *
mrb_debug_get_global_variable(struct mrb_state* mrb, const char *symname) {
  const char *vars_cstr;
  iv_tbl *t;

  if(mrb == NULL){
    return "{}";
  }
  t = mrb->globals;

  mrb->code_fetch_hook = NULL;
  vars_cstr = mrb_debug_get_variable(mrb, t, symname);
  mrb->code_fetch_hook = mrb_debug_code_fetch;

  return vars_cstr;
}

static mrb_bool
obj_iv_p(mrb_value obj)
{
  switch (mrb_type(obj)) {
    case MRB_TT_OBJECT:
    case MRB_TT_CLASS:
    case MRB_TT_MODULE:
    case MRB_TT_SCLASS:
    case MRB_TT_HASH:
    case MRB_TT_DATA:
    case MRB_TT_EXCEPTION:
      return TRUE;
    default:
      return FALSE;
  }
}

/*
 * Instance variables are read through the public API: since mruby 4.0 an object may keep them in
 * an object shape (MRB_FL_OBJ_SHAPED), and then obj->iv does not point to an iv_tbl.
 */
static int
debug_iv_name_i(mrb_state *mrb, mrb_sym sym, mrb_value val, void *p)
{
  mrb_ary_push(mrb, *(mrb_value *)p, mrb_sym_str(mrb, sym));
  return 0;
}

static const char *
mrb_debug_get_instance_variables(struct mrb_state* mrb) {
  mrb_value self_obj;
  mrb_value vars;
  const char *vars_cstr;

  if (mrb == NULL) {
    return "[]";
  }

  self_obj = mrb->c->ci->stack[0];
  if (!obj_iv_p(self_obj)) {
    return "[]";
  }
  mrb->code_fetch_hook = NULL;
  vars = mrb_ary_new(mrb);
  mrb_iv_foreach(mrb, self_obj, debug_iv_name_i, &vars);
  vars_cstr = mrb_str_to_cstr(mrb, mrb_funcall(mrb, vars, "inspect", 0));

  mrb->code_fetch_hook = mrb_debug_code_fetch;
  return vars_cstr;
}

static const char *
mrb_debug_get_instance_variable(struct mrb_state* mrb, const char *symname) {
  mrb_value self_obj;
  mrb_value var;
  mrb_value val;
  mrb_sym sym;
  const char *vars_cstr;

  if (mrb == NULL) {
    return "{}";
  }

  self_obj = mrb->c->ci->stack[0];
  if (!obj_iv_p(self_obj)) {
    return "{}";
  }
  mrb->code_fetch_hook = NULL;
  var = mrb_hash_new(mrb);
  sym = mrb_intern_cstr(mrb, symname);
  if (mrb_iv_defined(mrb, self_obj, sym)) {
    val = mrb_iv_get(mrb, self_obj, sym);
    mrb_hash_set(mrb, var, mrb_str_new_cstr(mrb, "name"), mrb_sym_str(mrb, sym));
    if (mrb_nil_p(val) || mrb_true_p(val) || mrb_false_p(val) || mrb_string_p(val) || mrb_fixnum_p(val)) {
      mrb_hash_set(mrb, var, mrb_str_new_cstr(mrb, "value"), mrb_funcall(mrb, val, "inspect", 0));
    } else {
      mrb_hash_set(mrb, var, mrb_str_new_cstr(mrb, "value"), mrb_any_to_s(mrb, val));
    }
    mrb_hash_set(mrb, var, mrb_str_new_cstr(mrb, "type"),
                 mrb_str_new_cstr(mrb, mrb_obj_classname(mrb, val)));
  }
  vars_cstr = mrb_str_to_cstr(mrb, mrb_funcall(mrb, var, "inspect", 0));

  mrb->code_fetch_hook = mrb_debug_code_fetch;
  return vars_cstr;
}

static mrb_value
mrb_debug_get_local_variables_m(struct mrb_state* mrb, mrb_value self)
{
  /* mrb->c->ci is this C function, the variables are the ones of its caller */
  const char *str = debug_get_local_variables_ci(mrb, mrb->c->ci - 1);
  return mrb_str_new_cstr(mrb, str);
}

static mrb_value
mrb_debug_get_global_variables_m(struct mrb_state* mrb, mrb_value self)
{
  const char *str = mrb_debug_get_global_variables(mrb);
  return mrb_str_new_cstr(mrb, str);
}

static mrb_value
mrb_debug_get_instance_variables_m(struct mrb_state* mrb, mrb_value self)
{
  const char *str = mrb_debug_get_instance_variables(mrb);
  return mrb_str_new_cstr(mrb, str);
}

static mrb_value
mrb_debug_get_global_variable_m(struct mrb_state* mrb, mrb_value self)
{
  mrb_sym sym;
  const char *symname;
  const char *value;
  mrb_get_args(mrb, "n", &sym);
  symname = mrb_sym2name(mrb, sym);
  value = mrb_debug_get_global_variable(mrb, symname);
  return mrb_str_new_cstr(mrb, value);
}

static mrb_value
mrb_debug_get_instance_variable_m(struct mrb_state* mrb, mrb_value self)
{
  mrb_sym sym;
  const char *symname;
  const char *value;
  mrb_get_args(mrb, "n", &sym);
  symname = mrb_sym2name(mrb, sym);
  value = mrb_debug_get_instance_variable(mrb, symname);
  return mrb_str_new_cstr(mrb, value);
}

static mrb_value
mrb_debug_get_local_variable_m(struct mrb_state* mrb, mrb_value self)
{
  mrb_sym sym;
  const char *symname;
  const char *value;
  mrb_get_args(mrb, "n", &sym);
  symname = mrb_sym2name(mrb, sym);
  value = debug_get_local_variable_ci(mrb, mrb->c->ci - 1, symname);
  return mrb_str_new_cstr(mrb, value);
}

void mrb_mruby_debug_gem_init(mrb_state *mrb)
{
  struct RClass *debug;

  mrb->code_fetch_hook = mrb_debug_code_fetch;

  debug = mrb_define_module(mrb, "Debug");
  mrb_define_class_method(mrb, debug, "local_variables", mrb_debug_get_local_variables_m, MRB_ARGS_NONE());
  mrb_define_class_method(mrb, debug, "local_variable", mrb_debug_get_local_variable_m, MRB_ARGS_REQ(1));
  mrb_define_class_method(mrb, debug, "global_variables", mrb_debug_get_global_variables_m, MRB_ARGS_NONE());
  mrb_define_class_method(mrb, debug, "global_variable", mrb_debug_get_global_variable_m, MRB_ARGS_REQ(1));
  mrb_define_class_method(mrb, debug, "instance_variables", mrb_debug_get_instance_variables_m, MRB_ARGS_NONE());
  mrb_define_class_method(mrb, debug, "instance_variable", mrb_debug_get_instance_variable_m, MRB_ARGS_REQ(1));
  mrb_define_class_method(mrb, debug, "arm_cfunc_step", mrb_debug_arm_cfunc_step_m, MRB_ARGS_NONE());
  mrb_define_class_method(mrb, debug, "cfunc_target", mrb_debug_cfunc_target_m, MRB_ARGS_NONE());
  mrb_define_class_method(mrb, debug, "frame_count", mrb_debug_frame_count_m, MRB_ARGS_NONE());
  mrb_define_class_method(mrb, debug, "frame", mrb_debug_frame_m, MRB_ARGS_REQ(1));

}

void mrb_mruby_debug_gem_final(mrb_state *mrb)
{
}

