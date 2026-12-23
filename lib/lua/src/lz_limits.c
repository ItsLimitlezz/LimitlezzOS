#include "lz_limits.h"
unsigned lz_lua_work;
unsigned lz_lua_seed;
int lz_lua_stopping;
void (*lz_lua_check)(struct lua_State *L);
const char *lz_lua_stack_limit;
int lz_lua_stack_told;
