#if defined(__linux__) && __STDC_HOSTED__
/* glibc's errno.h includes linux/errno.h before lx_os.h has finished. */
#include_next <linux/errno.h>
#else
#include "lx_os.h"
#endif
