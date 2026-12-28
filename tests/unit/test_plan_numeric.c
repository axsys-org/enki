#include "test.h"
#include "test_eval.h"
#include "../../pkg/plan/src/jit.h"

TEST(exec, numeric_opcodes_are_ingest_only) {
  test_rt rt = test_rt_new();
  for (pl_op_t op = OP_ADD; op <= OP_NOP; op++) {
    pl_val row[] = {op, 2, 0, 0, OP_RET};
    ASSERT_NULL(test_decode_ops(rt.t, 5, row));
  }
  for (pl_op_t op = OP_SLOT_ADD; op < PL_DISPATCH_COUNT; op++) {
    pl_val row[] = {op, 0, OP_RET};
    ASSERT_NULL(test_decode_ops(rt.t, 3, row));
  }
  test_rt_free(&rt);
}

/* Compare specialised execution with the same decoded call forced through
 * the generic handler, including every small fuel quantum and GC at yields. */
TEST(exec, numeric_exec_matches_generic) {
  const pl_val names[] = {ax_s3('A', 'd', 'd'), ax_s3('S', 'u', 'b'),
                          ax_s3('C', 'm', 'p')};
  const pl_op_t specialised[] = {OP_ADD,      OP_SUB,      OP_CMP, OP_TAIL_ADD,
                                 OP_TAIL_SUB, OP_TAIL_CMP, OP_CMP};
  for (unsigned op = 0; op < 7; op++) {
    test_rt rt = test_rt_new();
    pl_thread* t = rt.t;
    size_t base = t->vsp;
    for (unsigned input = 0; input < 11; input++) {
      for (unsigned fuel = 2; fuel <= 9; fuel++) {
        unsigned reference_yields = 0;
        uint64_t reference_result = 0;
        for (unsigned fast = 0; fast < 2; fast++) {
          pl_vpush(t, pl_pin(t, 66));
          bool branch = op == 6;
          bool tail = op >= 3 && !branch;
          pl_val row[22] = {
              OP_PUSH_VAR,   1,     OP_PUSH_VAR,     2,
              OP_CALL_KNOWN, 2,     t->vstack[base], names[branch ? 2 : op % 3],
              OP_RET,        OP_RET};
          if (branch) {
            const pl_val arms[] = {
                OP_BR,       3,           13,     16,          19,
                OP_PUSH_LIT, 30,          OP_RET, OP_PUSH_LIT, 31,
                OP_RET,      OP_PUSH_LIT, 32,     OP_RET};
            memcpy(row + 8, arms, sizeof(arms));
          } else if (tail) {
            row[4] = OP_MK_THK;
            row[6] = PL_BAN_PRIM_KNOWN;
            row[7] = t->vstack[base];
            row[8] = names[branch ? 2 : op % 3];
          }
          pl_code* code = test_decode_ops(t, branch ? 22 : tail ? 10 : 9, row);
          ASSERT_NOT_NULL(code);
          pl_jit_free(code);
          ASSERT_EQ(code->ops[4], specialised[op]);
          /* Exercise both environment-backed and stack-backed exec frames. */
          if (input & 1u)
            code->max_var = UINT32_MAX;
          if (!fast)
            code->ops[4] = tail ? OP_TAILCALL : OP_CALL_KNOWN;
          t->vsp = base;
          test_code_pin(&rt, 2, code);
          /* greater, less, equal, overflow, bignat, lazy first/second,
           * and a WHNF non-nat (coerced to zero). */
          pl_vpush(t, input == 1   ? 1
                      : input == 2 ? 2
                      : input == 3 ? PL_NAT63_MAX
                                   : 40);
          pl_vpush(t, 2);
          pl_val replacement;
          if (input == 4) {
            replacement = pl_mk_nat_u64(t, UINT64_C(1) << 63);
            t->vstack[base + 1] = replacement;
          }
          if (input == 5) {
            replacement = test_thunk(t, 40);
            t->vstack[base + 1] = replacement;
          }
          if (input == 6) {
            replacement = test_thunk(t, 2);
            t->vstack[base + 2] = replacement;
          }
          if (input == 7) {
            replacement = pl_pin(t, 123);
            t->vstack[base + 1] = replacement;
          }
          if (input == 8 || input == 9) {
            replacement = pl_mk_nat_u64(t, UINT64_C(1) << 63);
            t->vstack[base + 2] = replacement;
            if (input == 8)
              t->vstack[base + 1] = replacement;
          }
          if (input == 10) {
            t->vstack[base + 1] = PL_NAT63_MAX;
            t->vstack[base + 2] = PL_NAT63_MAX;
          }
          pl_gc_reserve(t, PL_THKE_CELLS(3));
          pl_val call = pl_mk_thke(t, PL_BAN_FAST, 3, &t->vstack[base]);
          t->vsp = base + 1;
          size_t fsp = t->fsp;
          pl_thread_start(t, call);
          unsigned yields = test_run_collect(t, fuel);
          uint64_t result = pl_nat_u64_clamp(pl_thread_result(t));
          if (!fast) {
            reference_yields = yields;
            reference_result = result;
          } else {
            ASSERT_EQ(result, reference_result);
            ASSERT_EQ(yields, reference_yields);
          }
          ASSERT_EQ(t->vsp, base + 1);
          ASSERT_EQ(t->fsp, fsp);
          pl_pin_set_code(pl_as(PL_TAG_PIN, t->vstack[base]), NULL);
          pl_bytecode_free(code);
          t->vsp = base;
        }
      }
    }
    test_rt_free(&rt);
  }
}

/* The second slot can alias the first push, absent on the fused path. */
TEST(exec, slot_arithmetic_matches_canonical) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, test_p66(t));
  for (unsigned form = 0; form < 3; form++) {
    // clang-format off
    pl_val ops[] = {
      OP_PUSH_VAR, 1,
      OP_PUSH_SLOT, 0,
      form ? OP_PUSH_SLOT : OP_PUSH_LIT, form ? form - 1 : 2,
      OP_CALL_KNOWN, 2, t->vstack[0], ax_s3('A', 'd', 'd'),
      OP_RET
    };
    // clang-format on
    pl_code* c = test_decode_ops(t, sizeof ops / sizeof ops[0], ops);
    ASSERT_NOT_NULL(c);
    ASSERT_NOT_NULL(c->batch_ops);
    ASSERT_EQ(c->batch_ops[2], form ? OP_SLOT_ADD : OP_SLOT_ADD_LIT);
    ASSERT_EQ(c->ops[2], OP_PUSH_SLOT);
    pl_op_t* slots = c->batch_ops;
    pl_jit_free(c);
    test_code_pin(&rt, 1, c);
    for (unsigned input = 0; input < 3; input++) {
      for (unsigned fuel = 2; fuel <= 12; fuel++) {
        uint64_t expected = 0;
        unsigned expected_yields = 0;
        for (unsigned fast = 0; fast < 2; fast++) {
          c->batch_ops = fast ? slots : NULL;
          pl_val arg = input == 0   ? 7
                       : input == 1 ? PL_NAT63_MAX
                                    : test_thunk(t, 7);
          test_start_call1(t, t->vstack[1], arg);
          unsigned yields = test_run_collect(t, fuel);
          ASSERT_EQ(t->vsp, 2);
          ASSERT_EQ(t->fsp, 0);
          uint64_t result = pl_nat_u64_clamp(t->result);
          if (!fast) {
            expected = result;
            expected_yields = yields;
          }
          ASSERT_EQ(result, expected);
          ASSERT_EQ(yields, expected_yields);
        }
      }
    }
    c->batch_ops = slots;
    pl_pin_set_code(pl_ptr(t->vstack[1]), NULL);
    pl_bytecode_free(c);
    t->vsp = 1;
  }
  test_rt_free(&rt);
}

TEST(exec, slot_sub_forwards_a_unary_tail_argument) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, test_p66(t));
  /* Sub 9 x must force a lazy second operand. */
  // clang-format off
  pl_val ops[] = {
    OP_PUSH_LIT, 9,
    OP_PUSH_VAR, 1,
    OP_PUSH_SLOT, 0,
    OP_PUSH_SLOT, 1,
    OP_CALL_KNOWN, 2, t->vstack[0], ax_s3('S', 'u', 'b'),
    OP_TAILBLK, 15, 1,
    OP_PUSH_SLOT, 0,
    OP_RET
  };
  // clang-format on
  pl_code* c = test_decode_ops(t, sizeof ops / sizeof ops[0], ops);
  ASSERT_NOT_NULL(c);
  ASSERT_NOT_NULL(c->batch_ops);
  ASSERT_EQ(c->batch_ops[4], OP_SLOT_SUB_TAIL);
  pl_jit_free(c);
  test_code_pin(&rt, 1, c);
  ASSERT_EQ(test_run_call1(t, t->vstack[1], 4), 5);
  ASSERT_EQ(test_run_call1(t, t->vstack[1], 10), 0);
  pl_val lazy = test_thunk(t, 4);
  ASSERT_EQ(test_run_call1(t, t->vstack[1], lazy), 5);
  /* Two call slots and the two operands fill the stack. The original
   * pushes must be able to grow it when the fused path declines. */
  size_t cap = t->vcap;
  while (t->vsp < cap - 4)
    pl_vpush(t, 0);
  ASSERT_EQ(test_run_call1(t, t->vstack[1], 3), 6);
  ASSERT_GT(t->vcap, cap);
  t->vsp = 2;
  pl_pin_set_code(pl_ptr(t->vstack[1]), NULL);
  pl_bytecode_free(c);
  test_rt_free(&rt);
}

TEST(exec, slot_tail_with_literal_handles_overflow_and_underflow) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, test_p66(t));
  for (unsigned add = 0; add <= 1; add++) {
    pl_val name = add ? ax_s3('A', 'd', 'd') : ax_s3('S', 'u', 'b');
    // clang-format off
    pl_val ops[] = {
      OP_PUSH_VAR, 1,
      OP_PUSH_SLOT, 0,
      OP_PUSH_LIT, 1,
      OP_CALL_KNOWN, 2, t->vstack[0], name,
      OP_TAILBLK, 13, 1,
      OP_PUSH_SLOT, 0,
      OP_RET
    };
    // clang-format on
    pl_code* c = test_decode_ops(t, sizeof ops / sizeof ops[0], ops);
    ASSERT_NOT_NULL(c);
    ASSERT_NOT_NULL(c->batch_ops);
    ASSERT_EQ(c->batch_ops[2],
              add ? OP_SLOT_ADD_LIT_TAIL : OP_SLOT_SUB_LIT_TAIL);
    pl_jit_free(c);
    test_code_pin(&rt, 1, c);
    ASSERT_EQ(test_run_call1(t, t->vstack[1], 4), add ? 5 : 3);
    pl_val r = test_run_call1(t, t->vstack[1], add ? PL_NAT63_MAX : 0);
    ASSERT_EQ(pl_nat_u64_clamp(r), add ? PL_NAT63_MAX + 1 : 0);
    pl_pin_set_code(pl_ptr(t->vstack[1]), NULL);
    pl_bytecode_free(c);
    t->vsp = 1;
  }
  test_rt_free(&rt);
}

TEST(exec, slot_tail_preserves_both_arguments) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, test_p66(t));
  /* Tail-call with (x+1, 9-x) or (x+1, 9-(x+1)). The latter needs
   * the first result on the operand stack for the second subtraction. */
  for (unsigned dependent = 0; dependent < 2; dependent++) {
    // clang-format off
    pl_val ops[] = {
      OP_PUSH_VAR, 1,
      OP_PUSH_LIT, 9,
      OP_PUSH_SLOT, 0,
      OP_PUSH_LIT, 1,
      OP_CALL_KNOWN, 2, t->vstack[0], ax_s3('A', 'd', 'd'),
      OP_PUSH_SLOT, 1,
      OP_PUSH_SLOT, dependent ? 2 : 0,
      OP_CALL_KNOWN, 2, t->vstack[0], ax_s3('S', 'u', 'b'),
      OP_TAILBLK, 23, 2,
      OP_MK_APP, 1,
      OP_RET
    };
    // clang-format on
    pl_code* c = test_decode_ops(t, sizeof ops / sizeof ops[0], ops);
    ASSERT_NOT_NULL(c);
    ASSERT_NOT_NULL(c->batch_ops);
    ASSERT_EQ(c->batch_ops[4], OP_SLOT_ADD_LIT);
    ASSERT_EQ(c->batch_ops[12], OP_SLOT_SUB_TAIL);
    pl_jit_free(c);
    test_code_pin(&rt, 1, c);
    for (unsigned k = 0; k < 3; k++) {
      pl_val x = k == 2 ? PL_NAT63_MAX : 4;
      pl_val arg = k == 1 ? test_thunk(t, x) : x;
      pl_val r = test_run_call1(t, t->vstack[1], arg);
      pl_cell* app = pl_as(PL_TAG_APP, r);
      ASSERT_NOT_NULL(app);
      ASSERT_EQ(pl_nat_u64_clamp(pl_app_head(app)), x + 1);
      ASSERT_EQ(pl_app_args(app)[0], k == 2 ? 0 : 5 - dependent);
    }
    pl_pin_set_code(pl_ptr(t->vstack[1]), NULL);
    pl_bytecode_free(c);
    t->vsp = 1;
  }
  test_rt_free(&rt);
}

static pl_code* literal_compare(pl_thread* t, uint32_t less) {
  // clang-format off
  pl_val ops[] = {
    OP_PUSH_VAR, 1,
    OP_PUSH_SLOT, 0,
    OP_PUSH_LIT, 4,
    OP_CALL_KNOWN, 2, t->vstack[0], ax_s3('C', 'm', 'p'),
    OP_BR, 3, less, 18, 21,
    OP_PUSH_LIT, 7,
    OP_RET,
    OP_PUSH_LIT, 8,
    OP_RET,
    OP_PUSH_LIT, 9,
    OP_RET
  };
  // clang-format on
  return test_decode_ops(t, sizeof ops / sizeof ops[0], ops);
}

TEST(exec, literal_compare_requires_three_forward_arms) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, test_p66(t));
  pl_code* c = literal_compare(t, 15);
  ASSERT_NOT_NULL(c);
  ASSERT_NOT_NULL(c->batch_ops);
  ASSERT_EQ(c->batch_ops[2], OP_SLOT_CMP_LIT_BR);
  pl_jit_free(c);
  test_code_pin(&rt, 1, c);
  for (unsigned k = 0; k < 3; k++) {
    ASSERT_EQ(test_run_call1(t, t->vstack[1], 3 + k), 7 + k);
    pl_val lazy = test_thunk(t, 3 + k);
    ASSERT_EQ(test_run_call1(t, t->vstack[1], lazy), 7 + k);
  }
  pl_pin_set_code(pl_ptr(t->vstack[1]), NULL);
  pl_bytecode_free(c);

  /* Even one backward edge requires the normal branch fuel check. */
  c = literal_compare(t, 2);
  ASSERT_NOT_NULL(c);
  ASSERT_NOT_NULL(c->batch_ops);
  ASSERT_EQ(c->batch_ops[2], OP_SLOT_CMP_BR);
  pl_bytecode_free(c);
  test_rt_free(&rt);
}

#ifdef PL_SLJIT
static void require_jit(void) {
  const char* enabled = getenv("PL_JIT");
  if (enabled && strcmp(enabled, "1") != 0)
    SKIP_TEST("disabled by PL_JIT");
}
TEST_FIXTURE(sljit, require_jit, NULL)

/* Missing operands force a side exit without changing the stack. */
static void warm_at_guard(pl_thread* t, pl_frame* frame, uint32_t pc) {
  for (unsigned k = 0; k < 128 && !pl_jit_compiled(frame->code); k++)
    ASSERT_EQ(pl_jit_run(t, frame, pc), pc);
  ASSERT(pl_jit_compiled(frame->code));
}

TEST(sljit, slot_arithmetic_guards_and_resume) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, test_p66(t));
  // clang-format off
  pl_val ops[] = {
    OP_PUSH_LIT, 41,
    OP_PUSH_SLOT, 0,
    OP_PUSH_LIT, 1,
    OP_CALL_KNOWN, 2, t->vstack[0], ax_s3('A', 'd', 'd'),
    OP_RET
  };
  // clang-format on
  pl_code* c = test_decode_ops(t, sizeof ops / sizeof ops[0], ops);
  ASSERT_NOT_NULL(c);
  ASSERT_NOT_NULL(c->jit_ops);
  ASSERT_EQ(c->ops[6], OP_ADD);
  pl_frame fr = {.code = c, .argbase = 1};
  t->fuel = 100;
  warm_at_guard(t, &fr, 2);
  ASSERT_EQ(pl_jit_dispatch(t, &fr, 0), PL_JIT_RETURN);
  ASSERT_EQ(t->vsp, 3);
  ASSERT_EQ(t->vstack[1], 41);
  ASSERT_EQ(t->vstack[2], 42);
  ASSERT_EQ(t->fuel, 96);

  /* All guards resume at the first push with both pushes pending. */
  t->vsp = 2;
  size_t capacity = t->vcap;
  pl_val values[] = {41, 41, PL_NAT63_MAX, t->vstack[0]};
  for (unsigned k = 0; k < 4; k++) {
    t->vstack[1] = values[k];
    t->fuel = k == 0 ? 3 : 100;
    t->vcap = k == 1 ? 3 : capacity;
    ASSERT_EQ(pl_jit_dispatch(t, &fr, 2), 2);
    ASSERT_EQ(t->vsp, 2);
    ASSERT_EQ(t->vstack[1], values[k]);
    ASSERT_EQ(t->fuel, k == 0 ? 3 : 100);
    t->vcap = capacity;
  }
  /* The interpreter can yield after either push. Never replay a push. */
  t->vstack[1] = 41;
  pl_vpush(t, 41);
  ASSERT_EQ(pl_jit_dispatch(t, &fr, 4), 4);
  ASSERT_EQ(t->vsp, 3);
  pl_vpush(t, 1);
  ASSERT_EQ(pl_jit_dispatch(t, &fr, 6), 6);
  ASSERT_EQ(t->vsp, 4);
  ASSERT_EQ(t->fuel, 100);
  pl_bytecode_free(c);
  test_rt_free(&rt);
}

TEST(sljit, slot_compare_takes_all_three_forward_arms) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, test_p66(t));
  pl_code* c = literal_compare(t, 15);
  ASSERT_NOT_NULL(c);
  ASSERT_NOT_NULL(c->jit_ops);
  ASSERT_EQ(c->ops[6], OP_CMP);
  pl_frame fr = {.code = c, .argbase = 1};
  t->fuel = 100;
  warm_at_guard(t, &fr, 2);
  for (unsigned k = 0; k < 3; k++) {
    t->vsp = 1;
    pl_vpush(t, 3 + k);
    t->fuel = 5;
    ASSERT_EQ(pl_jit_run(t, &fr, 2), PL_JIT_RETURN);
    ASSERT_EQ(t->vsp, 3);
    ASSERT_EQ(t->vstack[1], 3 + k);
    ASSERT_EQ(t->vstack[2], 7 + k);
    ASSERT_EQ(t->fuel, 1);
  }
  pl_bytecode_free(c);
  test_rt_free(&rt);
}

/* A loop entirely inside native code, with local block argument replacement.
 * Compare canonical dispatch, fused slot arithmetic and native execution
 * at every fuel quantum, collecting the moving heap at every suspension. */
TEST(sljit, loop_matches_interpreter_checkpoints) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, test_p66(t));
  // clang-format off
  pl_val ops[] = {
    OP_PUSH_VAR, 1,
    OP_FORCE,
    OP_PUSH_LIT, 0,
    OP_TAILBLK, 8, 2,
    OP_PUSH_SLOT, 0,
    OP_PUSH_LIT, 0,
    OP_CALL_KNOWN, 2, t->vstack[0], ax_s3('C', 'm', 'p'),
    OP_BR, 3, 21, 21, 24,
    OP_PUSH_SLOT, 1,
    OP_RET,
    OP_PUSH_SLOT, 0,
    OP_PUSH_LIT, 1,
    OP_CALL_KNOWN, 2, t->vstack[0], ax_s3('S', 'u', 'b'),
    OP_PUSH_SLOT, 1,
    OP_PUSH_SLOT, 0,
    OP_CALL_KNOWN, 2, t->vstack[0], ax_s3('A', 'd', 'd'),
    OP_TAILBLK, 8, 2,
    OP_RET
  };
  // clang-format on
  pl_code* c = test_decode_ops(t, sizeof ops / sizeof ops[0], ops);
  ASSERT_NOT_NULL(c);
  ASSERT_NOT_NULL(c->jit_ops);
  test_code_pin(&rt, 1, c); /* rooted at slot 1 */
  pl_op_t* overlay = c->jit_ops;
  pl_op_t* slots = c->batch_ops;
  ASSERT_NOT_NULL(slots);
  ASSERT_EQ(slots[8], OP_SLOT_CMP_LIT_BR);
  ASSERT_EQ(slots[24], OP_SLOT_SUB_LIT);
  ASSERT_EQ(slots[32], OP_SLOT_ADD_TAIL);
  for (unsigned env_backed = 0; env_backed < 2; env_backed++) {
    c->max_var = env_backed ? UINT32_MAX : 1;
    for (unsigned fuel = 2; fuel <= 33; fuel++) {
      unsigned reference_yields = 0;
      uint64_t reference_frames = 0;
      for (unsigned mode = 0; mode < 3; mode++) {
        c->batch_ops = mode ? slots : NULL;
        c->jit_ops = mode == 2 ? overlay : NULL;
        size_t base = t->vsp;
        pl_val arg = test_thunk(t, 20);
        test_start_call1(t, t->vstack[1], arg);
        unsigned yields = 0;
        uint64_t frames = 0;
        pl_run_status status;
        while ((status = pl_thread_run(t, fuel)) == PL_RUN_YIELDED) {
          ASSERT_LT(++yields, 2000);
          for (size_t k = 0; k < t->fsp; k++) {
            const pl_frame* frame = &t->fstack[k];
            frames = frames * 33 + frame->kind * 17;
            if (frame->kind == PL_F_EXEC || frame->kind == PL_F_EXECV)
              frames += frame->k;
          }
          pl_gc_collect_now(t);
        }
        ASSERT_EQ(status, PL_RUN_DONE);
        ASSERT_EQ(t->result, 210);
        ASSERT_EQ(t->vsp, base);
        ASSERT_EQ(t->fsp, 0);
        if (mode) {
          ASSERT_EQ(yields, reference_yields);
          ASSERT_EQ(frames, reference_frames);
        } else {
          reference_yields = yields;
          reference_frames = frames;
        }
      }
    }
  }
  ASSERT(pl_jit_compiled(c));
  c->batch_ops = slots;
  c->jit_ops = overlay;
  pl_pin_set_code(pl_as(PL_TAG_PIN, t->vstack[1]), NULL);
  pl_bytecode_free(c);
  test_rt_free(&rt);
}

TEST(sljit, numeric_loop_commits_whole_iterations) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, test_p66(t));
  /* Rotate two slots while incrementing a third. Enter at the backward
   * transfer so the first iteration already uses the register loop. */
  enum { HEAD = 9, DONE = 22, BODY = 25, ADD = 29, TAIL = 37 };
  for (unsigned mask = 1; mask < 7; mask++) {
    // clang-format off
    pl_val ops[] = {
      OP_PUSH_LIT, 0, OP_PUSH_LIT, 0, OP_PUSH_LIT, 0,
      OP_TAILBLK, HEAD, 3,
      OP_PUSH_SLOT, 2, OP_PUSH_LIT, 5,
      OP_CALL_KNOWN, 2, t->vstack[0], ax_s3('C', 'm', 'p'),
      OP_BR, 3, mask & 1 ? BODY : DONE, mask & 2 ? BODY : DONE,
      mask & 4 ? BODY : DONE,
      OP_PUSH_SLOT, 2, OP_RET,
      OP_PUSH_SLOT, 1, OP_PUSH_SLOT, 0, OP_PUSH_SLOT, 2, OP_PUSH_LIT, 1,
      OP_CALL_KNOWN, 2, t->vstack[0], ax_s3('A', 'd', 'd'),
      OP_TAILBLK, HEAD, 3, OP_RET
    };
    // clang-format on
    pl_code* c = test_decode_ops(t, sizeof ops / sizeof ops[0], ops);
    ASSERT_NOT_NULL(c);
    ASSERT_NOT_NULL(c->jit_ops);
    ASSERT_EQ(c->ops[TAIL], OP_TAILBLK);
    pl_frame fr = {.code = c, .argbase = 1};
    t->fuel = 100;
    warm_at_guard(t, &fr, TAIL);
    pl_vpush(t, 11);
    pl_vpush(t, 22);
    pl_vpush(t, 0);
    for (unsigned arm = 0; arm < 3; arm++) {
      t->vsp = 4;
      t->vstack[1] = 11;
      t->vstack[2] = 22;
      t->vstack[3] = 4 + arm;
      t->fuel = 9; /* one transfer, one full iteration, one step left */
      bool taken = (mask & (1u << arm)) != 0;
      ASSERT_EQ(pl_jit_run(t, &fr, TAIL), taken ? HEAD : PL_JIT_RETURN);
      ASSERT_EQ(t->fuel, taken ? 1 : 4);
      ASSERT_EQ(t->vsp, taken ? 4 : 5);
      ASSERT_EQ(t->vstack[1], taken ? 22 : 11);
      ASSERT_EQ(t->vstack[2], taken ? 11 : 22);
      ASSERT_EQ(t->vstack[3], 4 + arm + taken);
    }
    if (mask == 4) {
      t->vsp = 4;
      t->fuel = 100;
      size_t cap = t->vcap;
      t->vcap = 7; /* four scratch slots needed, only three available */
      ASSERT_EQ(pl_jit_run(t, &fr, TAIL), HEAD);
      t->vcap = cap;
      ASSERT_EQ(t->fuel, 99);
      ASSERT_EQ(t->vsp, 4);
      t->vstack[1] = t->vstack[0]; /* non-nat in a pass-through slot */
      ASSERT_EQ(pl_jit_run(t, &fr, TAIL), HEAD);
      ASSERT_EQ(t->fuel, 98);
      ASSERT_EQ(t->vstack[1], t->vstack[0]);

      /* Two successful swaps, then overflow. The ordinary path must see
       * both original arguments and the two pending pushes of the third. */
      t->vstack[1] = 11;
      t->vstack[2] = 22;
      t->vstack[3] = PL_NAT63_MAX - 2;
      t->fuel = 100;
      ASSERT_EQ(pl_jit_run(t, &fr, TAIL), ADD);
      ASSERT_EQ(t->fuel, 82);
      ASSERT_EQ(t->vsp, 6);
      ASSERT_EQ(t->vstack[1], 11);
      ASSERT_EQ(t->vstack[2], 22);
      ASSERT_EQ(t->vstack[3], PL_NAT63_MAX);
      ASSERT_EQ(t->vstack[4], 22);
      ASSERT_EQ(t->vstack[5], 11);
    }
    t->vsp = 1;
    pl_bytecode_free(c);
  }
  test_rt_free(&rt);
}

TEST(sljit, loop_subtraction_uses_only_the_proven_positive_slot) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, test_p66(t));
  enum { HEAD = 7, DONE = 20, BODY = 23, TAIL = 33 };
  /* Enter the same body on each possible comparison outcome. One
   * iteration must commit before the next header runs out of fuel. */
  for (unsigned arm = 0; arm < 3; arm++) {
    for (unsigned step = 1; step <= 2; step++) {
      // clang-format off
      pl_val ops[] = {
        OP_PUSH_LIT, 0, OP_PUSH_LIT, 0, OP_TAILBLK, HEAD, 2,
        OP_PUSH_SLOT, 0, OP_PUSH_SLOT, 1,
        OP_CALL_KNOWN, 2, t->vstack[0], ax_s3('C', 'm', 'p'),
        OP_BR, 3, arm == 0 ? BODY : DONE, arm == 1 ? BODY : DONE,
        arm == 2 ? BODY : DONE,
        OP_PUSH_SLOT, 0, OP_RET,
        OP_PUSH_SLOT, 0, OP_PUSH_LIT, step,
        OP_CALL_KNOWN, 2, t->vstack[0], ax_s3('S', 'u', 'b'),
        OP_PUSH_SLOT, 1, OP_TAILBLK, HEAD, 2, OP_RET
      };
      // clang-format on
      pl_code* c = test_decode_ops(t, sizeof ops / sizeof ops[0], ops);
      ASSERT_NOT_NULL(c);
      ASSERT_NOT_NULL(c->jit_ops);
      ASSERT_EQ(c->ops[TAIL], OP_TAILBLK);
      pl_frame fr = {.code = c, .argbase = 1};
      t->fuel = 100;
      warm_at_guard(t, &fr, TAIL);
      pl_vpush(t, arm == 2 ? 1 : 0);
      pl_vpush(t, arm == 0 ? 1 : 0);
      t->fuel = 9;
      ASSERT_EQ(pl_jit_run(t, &fr, TAIL), HEAD);
      ASSERT_EQ(t->fuel, 1);
      ASSERT_EQ(t->vsp, 3);
      ASSERT_EQ(t->vstack[1], 0);
      ASSERT_EQ(t->vstack[2], arm == 0 ? 1 : 0);
      t->vsp = 1;
      pl_bytecode_free(c);
    }
  }
  test_rt_free(&rt);
}

TEST(sljit, numeric_loop_clamps_nested_subtraction) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, test_p66(t));
  enum { TAIL = 35 };
  /* While 0 < x, compute x - (x + 1). Subtraction must saturate. */
  // clang-format off
  pl_val ops[] = {
    OP_PUSH_LIT, 7, OP_TAILBLK, 5, 1,
    OP_PUSH_LIT, 0, OP_PUSH_SLOT, 0,
    OP_CALL_KNOWN, 2, t->vstack[0], ax_s3('C', 'm', 'p'),
    OP_BR, 3, 21, 18, 18,
    OP_PUSH_SLOT, 0, OP_RET,
    OP_PUSH_SLOT, 0, OP_PUSH_SLOT, 0, OP_PUSH_LIT, 1,
    OP_CALL_KNOWN, 2, t->vstack[0], ax_s3('A', 'd', 'd'),
    OP_CALL_KNOWN, 2, t->vstack[0], ax_s3('S', 'u', 'b'),
    OP_TAILBLK, 5, 1, OP_RET
  };
  // clang-format on
  pl_code* c = test_decode_ops(t, sizeof ops / sizeof ops[0], ops);
  ASSERT_NOT_NULL(c);
  ASSERT_NOT_NULL(c->jit_ops);
  pl_frame fr = {.code = c, .argbase = 1};
  t->fuel = 100;
  warm_at_guard(t, &fr, TAIL);
  pl_vpush(t, 7);
  ASSERT_EQ(pl_jit_run(t, &fr, TAIL), PL_JIT_RETURN);
  ASSERT_EQ(t->fuel, 85);
  ASSERT_EQ(t->vsp, 3);
  ASSERT_EQ(t->vstack[1], 0);
  ASSERT_EQ(t->vstack[2], 0);
  pl_bytecode_free(c);
  test_rt_free(&rt);
}
#endif
