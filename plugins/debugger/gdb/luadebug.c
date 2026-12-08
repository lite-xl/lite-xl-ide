#ifdef LUADEBUG_STANDALONE
  #include <lua.h>
  #include <lauxlib.h>
  #include <lualib.h>
#else
  #define LITE_XL_PLUGIN_ENTRYPOINT
  #include <lite_xl_plugin_api.h>
#endif
#include "luadebug.h"

#ifdef LUADEBUG_STANDALONE
int luaopen_luadebug(lua_State* L) {  
#else
int luaopen_lite_xl_luadebug(lua_State* L, void* XL) {
  lite_xl_plugin_init(XL);
#endif
  int results = lua_debug_open(L);
  if (results == 2) {
    fprintf(stderr, "error loading luadebug: %s\n", lua_tostring(L, -1));
  }
  return results;
}
