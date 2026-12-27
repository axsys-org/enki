#include "test.h"
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

#include "../../pkg/enki/src/wisp_internal.h"
#include "plan/debug.h"
#include "plan/store.h"

typedef struct wisp_fixture {
  pl_store* store;
  pl_heap* heap;
  en_wisp* w;
} wisp_fixture;

static wisp_fixture fix_with(en_wisp* (*create)(pl_heap*)) {
  wisp_fixture f;
  f.store = pl_store_new_mem();
  f.heap = pl_heap_new(1 << 16, f.store);
  f.w = create(f.heap);
  f.w->err_f = true;
  return f;
}

static wisp_fixture fix_new(void) {
  return fix_with(en_wisp_new);
}

static void fix_free(wisp_fixture* f) {
  en_wisp_free(f->w);
  pl_heap_free(f->heap);
  pl_store_free(f->store);
}

static char* eval_str(wisp_fixture* f, const char* src) {
  char* cur = (char*)src;
  pl_val form = en_wisp_parse(f->w, &cur);
  pl_val out = en_wisp_eval(f->w, form);
  out = en_run_nf(f->w, out);
  return en_wisp_print(f->w, out, NULL);
}

#define ASSERT_EVALS(f, src, expect)                                           \
  do {                                                                         \
    char* got_c = eval_str(f, src);                                            \
    ASSERT_STR_EQ(got_c, expect, "%s evaluated to %s", src, got_c);            \
    free(got_c);                                                               \
  } while (0)

TEST(wisp, literals_and_rows) {
  wisp_fixture f = fix_new();
  if (setjmp(f.w->errjmp) != 0)
    FAIL_TEST("wisp error: %s", f.w->msg_c);
  ASSERT_EVALS(&f, "42", "42");
  ASSERT_EVALS(&f, "(#app 0 1 2 3)", "(0 1 2 3)");
  ASSERT_EVALS(&f, "\"hello\"", "\"hello\"");
  fix_free(&f);
}

TEST(wisp, op_application) {
  wisp_fixture f = fix_new();
  if (setjmp(f.w->errjmp) != 0)
    FAIL_TEST("wisp error: %s", f.w->msg_c);
  ASSERT_EVALS(&f, "(#app (#pin 66) (\"Add\" 2 3))", "5");
  ASSERT_EVALS(&f, "(#app (#pin 66) (\"Mul\" 6 7))", "42");
  ASSERT_EVALS(&f, "(#app (#pin 0) (0 42))", "<42>");
  fix_free(&f);
}

TEST(wisp, laws_and_letrec) {
  wisp_fixture f = fix_new();
  if (setjmp(f.w->errjmp) != 0)
    FAIL_TEST("wisp error: %s", f.w->msg_c);
  pl_val forms[3];
  const char* srcs[3] = {
      "(#bind id (#law \"id\" (id x) x))",
      "(#bind k (#law \"k\" (k x y) x))",
      NULL,
  };
  for (int i = 0; i < 2; i++) {
    char* cur = (char*)srcs[i];
    forms[i] = en_wisp_parse(f.w, &cur);
    (void)en_wisp_eval(f.w, forms[i]);
  }
  ASSERT_EVALS(&f, "(#app id 9)", "9");
  ASSERT_EVALS(&f, "(#app k 7 8)", "7");
  /* letrec: f x = let a = b, b = x in a */
  {
    char* cur = (char*)"(#bind f (#law \"f\" (f x) a(b) b(x) a))";
    pl_val form = en_wisp_parse(f.w, &cur);
    (void)en_wisp_eval(f.w, form);
  }
  ASSERT_EVALS(&f, "(#app f 5)", "5");
  fix_free(&f);
}

TEST(wisp, macros_expand) {
  wisp_fixture f = fix_new();
  if (setjmp(f.w->errjmp) != 0)
    FAIL_TEST("wisp error: %s", f.w->msg_c);
  /* a user macro that rewrites (twice e) to (#app (#pin 66)
   * ("Add" e e)) is overkill here; instead check the simpler #app and
   * juxt machinery used by the assembler front end */
  ASSERT_EVALS(&f, "(#app (#pin 66) (\"If\" 0 1 2))", "2");
  ASSERT_EVALS(&f, "(#app (#pin 66) (\"If\" 5 1 2))", "1");
  fix_free(&f);
}

static pl_val macro_form(en_wisp* w, const char* text) {
  char* cur = (char*)text;
  return en_wisp_eval(w, en_wisp_parse(w, &cur));
}

static void check_macro_snapshots(wisp_fixture f) {
  en_wisp* w = f.w;
  if (setjmp(w->errjmp) != 0)
    FAIL_TEST("wisp error: %s", w->msg_c);

  /* Return the environment as a quoted value. The first binding remains
   * the root, even when later names sort before it. */
  en_wisp_putenv(w, 'k', false, 42);
  macro_form(w, "(#macro m (#law \"m\" (m e x) (1 e)))");
  size_t mark = en_root_mark(w);
  en_root_push(w, macro_form(w, "(m 0)"));
  pl_gc_collect_now(w->t);
  pl_val again = macro_form(w, "(m 0)");
  ASSERT_EQ(again, w->tmp_v[mark]);
  en_wisp_putenv(w, 'a', false, 7);
  en_wisp_putenv(w, 'z', false, 8);
  en_root_push(w, macro_form(w, "(m 0)"));
  pl_gc_collect_now(w->t);
  pl_cell* old = pl_as(PL_TAG_APP, w->tmp_v[mark]);
  pl_cell* tree = pl_as(PL_TAG_APP, w->tmp_v[mark + 1]);
  ASSERT_NOT_NULL(old);
  ASSERT_NOT_NULL(tree);
  ASSERT_EQ(pl_app_head(tree), 'k');
  ASSERT_EQ(pl_app_args(old)[2], 0);
  pl_cell* left = pl_as(PL_TAG_APP, pl_app_args(tree)[2]);
  pl_cell* right = pl_as(PL_TAG_APP, pl_app_args(tree)[3]);
  ASSERT_NOT_NULL(left);
  ASSERT_NOT_NULL(right);
  ASSERT_EQ(pl_app_head(left), 'a');
  ASSERT_EQ(pl_app_head(right), 'm');
  ASSERT_EQ(pl_app_args(pl_ptr(pl_app_args(old)[3]))[3], 0);
  ASSERT_EQ(pl_app_head(pl_ptr(pl_app_args(right)[3])), 'z');

  en_wisp_putenv(w, 'k', false, 99);
  pl_val changed = macro_form(w, "(m 0)");
  ASSERT_EQ(pl_app_args(pl_ptr(changed))[1], 99);
  ASSERT_EQ(pl_app_args(pl_ptr(w->tmp_v[mark]))[1], 42);
  macro_form(w, "(#export m k)");
  pl_val exported = macro_form(w, "(m 0)");
  ASSERT_EQ(pl_app_head(pl_ptr(exported)), 'm');
  ASSERT_EQ(pl_app_args(pl_ptr(exported))[3], 0);
  en_root_pop(w, mark);
  fix_free(&f);
}

TEST(wisp, macro_environment_snapshots) {
  check_macro_snapshots(fix_new());
}

TEST(wisp, managed_environment_snapshots) {
  check_macro_snapshots(fix_with(en_wisp_new_managed));
}

TEST(wisp, managed_environment_pending_edits) {
  wisp_fixture f = fix_with(en_wisp_new_managed);
  en_wisp* w = f.w;
  if (setjmp(w->errjmp) != 0)
    FAIL_TEST("wisp error: %s", w->msg_c);

  macro_form(w, "(#macro m (#law \"m\" (m e x) (1 e)))");
  en_root_push(w, macro_form(w, "(m 0)"));
  en_wisp_putenv(w, 'a', false, en_string_nat(w, "moving binding"));
  pl_gc_collect_now(w->t);
  pl_val tree = macro_form(w, "(m 0)");
  pl_cell* a = pl_ptr(pl_app_args(pl_ptr(tree))[2]);
  ASSERT_EQ(pl_app_args(a)[1], en_wisp_getenv(w, 'a')->val_v);
  ASSERT_EQ(pl_app_args(pl_ptr(w->tmp_v[0]))[2], 0);

  en_wisp_putenv(w, 'b', false, 7);
  en_wisp_putenv(w, 'b', true, 8);
  tree = macro_form(w, "(m 0)");
  a = pl_ptr(pl_app_args(pl_ptr(tree))[2]);
  pl_cell* b = pl_ptr(pl_app_args(a)[3]);
  ASSERT_EQ(pl_app_args(b)[1], 8);
  ASSERT_EQ(pl_app_args(b)[0], pl_app_args(pl_ptr(tree))[0]);

  en_wisp_putenv(w, 'z', false, 9);
  macro_form(w, "(#export m)");
  tree = macro_form(w, "(m 0)");
  ASSERT_EQ(pl_app_args(pl_ptr(tree))[2], 0);
  ASSERT_EQ(pl_app_args(pl_ptr(tree))[3], 0);
  fix_free(&f);
}

TEST(wisp, direct_environment_replacement) {
  wisp_fixture f = fix_new();
  en_wisp* w = f.w;
  if (setjmp(w->errjmp) != 0)
    FAIL_TEST("wisp error: %s", w->msg_c);

  en_wisp* other = en_wisp_new(f.heap);
  en_wisp_putenv(w, 'k', false, 42);
  macro_form(w, "(#macro m (#law \"m\" (m e x) (1 e)))");
  en_root_push(w, macro_form(w, "(m 0)"));

  other->env = w->env;
  w->env = NULL;
  en_wisp_putenv(w, 'k', false, 55);
  macro_form(w, "(#macro m (#law \"m\" (m e x) (1 e)))");
  pl_gc_collect_now(w->t);
  pl_val tree = macro_form(w, "(m 0)");
  ASSERT_EQ(pl_app_args(pl_ptr(tree))[1], 55);
  ASSERT_EQ(pl_app_args(pl_ptr(w->tmp_v[0]))[1], 42);

  en_env_entry* swap = w->env;
  w->env = other->env;
  other->env = swap;
  en_wisp_free(other);
  tree = macro_form(w, "(m 0)");
  ASSERT_EQ(pl_app_args(pl_ptr(tree))[1], 42);
  fix_free(&f);
}

TEST(wisp, direct_binding_edits) {
  wisp_fixture f = fix_new();
  en_wisp* w = f.w;
  if (setjmp(w->errjmp) != 0)
    FAIL_TEST("wisp error: %s", w->msg_c);

  en_wisp_putenv(w, 'k', false, 42);
  macro_form(w, "(#macro m (#law \"m\" (m e x) (1 e)))");
  en_env_entry* entry = en_wisp_getenv(w, 'k');
  en_root_push(w, macro_form(w, "(m 0)"));
  entry->val_v = 55;
  pl_val tree = macro_form(w, "(m 0)");
  ASSERT_EQ(pl_app_args(pl_ptr(tree))[1], 55);
  en_root_push(w, tree);
  pl_gc_collect_now(w->t);
  entry->mac_f = 1;
  tree = macro_form(w, "(m 0)");
  ASSERT_NEQ(pl_app_args(pl_ptr(tree))[0], pl_app_args(pl_ptr(w->tmp_v[1]))[0]);
  ASSERT_EQ(pl_app_args(pl_ptr(w->tmp_v[0]))[1], 42);
  entry->key_v = 'z';
  tree = macro_form(w, "(m 0)");
  ASSERT_EQ(pl_app_head(pl_ptr(tree)), 'z');
  ASSERT_NULL(en_wisp_getenv(w, 'k'));
  ASSERT_EQ(en_wisp_getenv(w, 'z'), entry);

  en_wisp_putenv(w, 'a', false, 73);
  w->env->key_v = 'z';
  tree = macro_form(w, "(m 0)");
  ASSERT_EQ(pl_app_args(pl_ptr(tree))[1], 73);
  ASSERT_EQ(pl_app_args(pl_ptr(tree))[3], 0);
  ASSERT_EQ(en_wisp_getenv(w, 'z')->val_v, 73);
  fix_free(&f);
}

TEST(wisp, error_reporting) {
  wisp_fixture f = fix_new();
  volatile bool failed = false;
  if (setjmp(f.w->errjmp) != 0) {
    failed = true;
    ASSERT_NOT_NULL(f.w->msg_c);
  } else {
    char* cur = (char*)"unbound-symbol-xyz";
    pl_val form = en_wisp_parse(f.w, &cur);
    (void)en_wisp_eval(f.w, form);
  }
  ASSERT(failed);
  fix_free(&f);
}
