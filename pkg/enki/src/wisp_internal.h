#ifndef EN_WISP_INTERNAL_H
#define EN_WISP_INTERNAL_H

#include "enki/wisp.h"

/* Only for drivers that own the list and route every mutation through
 * en_wisp_set_env or en_wisp_putenv. Treat lookup results as read-only. */
en_wisp* en_wisp_new_managed(pl_heap* heap);

#endif
