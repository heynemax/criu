#ifndef __CR_LUO_H__
#define __CR_LUO_H__

#include <stdbool.h>

/*
 * On dump it creates a mapping table.
 * On restore, it opens the luo session provided as cli argument
 */
int luo_init(bool is_restore);

/*
 * depending on whether O_CREATE does either just create an empty memfd
 * or retrieves the memfd from the luo session
 */
int luo_open_memfd(char *name, unsigned long oflags);

/*
 * On dump registers all memfd's created via luo_open_memfd with the luo session for preservation.
 * closes memfd
 *
 * On restore it just finishes the luo session
 */
int luo_finalize(bool is_restore);

#endif /* __CR_LUO_H__ */

