#ifndef PL_PLANGRM_IR_H
#define PL_PLANGRM_IR_H

#include "plan/value.h"

/* The allocation-only ingest IR. Extend this with eager CALL/FORCE/BR and
 * strictness/free-variable analysis as the optimization passes are ported.
 * Keys are globally unique; 0..depth are law environment slots. */
typedef struct pg_proc pg_proc;
typedef struct pg_stmt pg_stmt;

typedef struct {
  enum { PG_REF, PG_CNS } kind;
  union {
    uint32_t key;
    pl_val val;
  };
} pg_atom;

typedef struct {
  size_t n;
  pg_atom* items;
} pg_atoms;

typedef struct {
  enum { PG_FAST, PG_SLOW } kind;
  pg_atom fn; /* FAST always has a constant head. */
  pg_atoms args;
} pg_call;

typedef struct {
  enum { PG_CLOSE, PG_DELAY } kind;
  union {
    struct {
      pg_atom fn;
      pg_atoms args;
    } close;
    pg_proc* delay;
  };
} pg_alloc;

typedef struct {
  uint32_t key;
  pg_alloc rhs;
} pg_binding;

struct pg_stmt {
  pg_stmt* next;
  enum { PG_LET, PG_REC, PG_CALL, PG_RET } kind;
  union {
    pg_binding let;
    struct {
      size_t n;
      pg_binding* items;
    } rec;
    struct {
      uint32_t key;
      pg_call op;
    } call;
    pg_atom ret;
  };
};

struct pg_proc {
  /* Ingest only: all arguments are lazy; nested delay procs have no args. */
  size_t nargs;
  uint32_t* args;
  pg_stmt* first;
  pg_stmt* last;
};

#endif
