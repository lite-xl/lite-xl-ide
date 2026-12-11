#ifndef LUADEBUG_H
#define LUADEBUG_H

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <error.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <netinet/in.h>


typedef enum {
  STATE_STOPPED,
  STATE_LATCHED,
  STATE_LATCH_FALLING,
  STATE_RUNNING,
  STATE_CONTINUING,
  STATE_STEPPING,
  STATE_STEPPING_OVER,
  STATE_STEPPING_INTO,
  STATE_STEPPING_OUT
} lua_debug_server_state;

typedef unsigned int function_id_t;
typedef struct {
  lua_debug_server_state state;
  int serverfd;
  int nodefd;
  
  int has_breakpoints;
  
  function_id_t line_function_id; // the id of the function that we last processed a line event in
  function_id_t interacted_function_id; // the id of the function we last issued a interacted in
  
} lua_debug_server_info;

/* 32bit fnv-1a hash */
#define HASH_INITIAL 2166136261
#define HASH_UNSET 0

static void hash(unsigned *h, const void *data, int size) {
  const unsigned char *p = data;
  while (size--) {
    *h = (*h ^ *p++) * 16777619;
  }
}


#define LUADEBUGSERVER_INFOSTRUCT 1
#define LUADEBUG_BIND "127.0.0.1"
#define LUADEBUG_PORT 48656


static void logger(const char* format, ...) {
  FILE* file = fopen("/tmp/test", "ab");
  va_list args;
  va_start(args, format);
  vfprintf(file, format, args);
  va_end(args);
  fclose(file);
}

static lua_debug_server_info* lua_debug_server_toinfo(lua_State* L, int index) {
  lua_rawgeti(L, index, LUADEBUGSERVER_INFOSTRUCT);
  lua_debug_server_info* info = lua_touserdata(L, -1);
  lua_pop(L, 1);
  return info;
}

static void lua_debug_setblock(int fd, int block) {
  int flags = fcntl(fd, F_GETFL, 0);
  fcntl(fd, F_SETFL, block ? (flags & ~O_NONBLOCK) : (flags | O_NONBLOCK));
}

static int lua_debug_server_send(lua_debug_server_info* info, const char* format, ...) {
  va_list args;
  va_start(args, format);
  int length;
  char buffer[1024]={0};
  length = vsnprintf(&buffer[sizeof(length)], sizeof(buffer) - sizeof(length), format, args);
  va_end(args);
  *((int*)&buffer[0]) = length;
  return send(info->nodefd, buffer, length + sizeof(length), 0);
}

const char* event_name(int event) {
  switch (event) {
    case LUA_HOOKCALL: return "call";
    case LUA_HOOKLINE: return "line";
    case LUA_HOOKRET: return "return";
  }
  return NULL;
}

static int recv_run_command(lua_State* L, lua_debug_server_info* info, int block) {
  int length;
  lua_debug_setblock(info->nodefd, block);
  int result = recv(info->nodefd, &length, sizeof(length), 0);
  char* buffer = NULL;
  if (result > 0) {
    lua_debug_setblock(info->nodefd, 1);
    buffer = malloc(length+1);
    buffer[length] = 0;
    result = recv(info->nodefd, buffer, length, 0);
  }
  if (result == -1 && errno != EAGAIN && errno != EWOULDBLOCK) {
    fprintf(stderr, "disconnecting from lua debug pipe %s:%d: %s\n", LUADEBUG_BIND, LUADEBUG_PORT, strerror(errno));
    lua_sethook(L, NULL, 0, 0);
  }
  if (result == 0) {
    fprintf(stderr, "lua debug pipe closed, pausing and waiting for new connection %s:%d\n", LUADEBUG_BIND, LUADEBUG_PORT);
    close(info->nodefd);
    info->nodefd = 0;
    info->state = STATE_STOPPED;
  }
  if (buffer) {
    logger("COMMAND: %s\n", buffer);
    if (luaL_dostring(L, buffer)) {
      logger("ERROR\n");
      lua_debug_server_send(info, "{\"error\":\"%s\"}", lua_tostring(L, -1));
      lua_pop(L, 1);
    }
    logger("WTF: %d\n", info->state);
    free(buffer);
    return 1;
  }
  return 0;
}

static void stop_execution(lua_debug_server_info* info, lua_Debug* ar) {
  info->state = STATE_STOPPED;
  lua_debug_server_send(info, "{\"context\":%u,\"state\":\"stopped\",\"function\":\"%s\",\"source\":\"%s\",\"line\":%d}", info->line_function_id, ar->name, &ar->source[1], ar->currentline);
}

static void transition_to_c(lua_State* L, lua_debug_server_info* info, lua_Debug* current_context, const void* function) {
  if (function) {
    lua_debug_server_send(info, "{\"context\":%u,\"state\":\"transition\",\"source\":\"%s\",\"line\":%d,\"function\":\"%p\"}", info->line_function_id, current_context->source, current_context->currentline, function);
  } else {
    lua_debug_server_send(info, "{\"context\":%u,\"state\":\"transition\",\"source\":\"%s\",\"line\":%d}", info->line_function_id, current_context->source, current_context->currentline);
  }
  logger("TRANSITION RECV EMPTY COMMAND");
  recv_run_command(L, info, 1); // should receive an empty string to indicate the parent program is ready
  logger("TRANSITION FINISH RECV EMPTY COMMAND");
}

static int is_c_above(lua_State* L, lua_debug_server_info* info) {
  lua_Debug stackar;
  if (!lua_getstack(L, 1, &stackar)) {
    return 1;
  } else {
    lua_getinfo(L, "S", &stackar);
    return strcmp(stackar.what, "C") == 0;
  }
}

static unsigned get_function_id(lua_Debug* context) {
  unsigned function_id = HASH_INITIAL;
  hash(&function_id, context->source, strlen(context->source));
  if (context->name)
    hash(&function_id, context->name, strlen(context->name));
  hash(&function_id, context->what, strlen(context->what));
  hash(&function_id, context->namewhat, strlen(context->namewhat));
  return function_id;
}

static void lua_debug_server_debughook(lua_State* L, lua_Debug *current_context) {
  lua_getglobal(L, "__debug");
  lua_debug_server_info* info = lua_debug_server_toinfo(L, -1);
  lua_getinfo(L, "Sln", current_context);
  function_id_t current_function_id = get_function_id(current_context);
  function_id_t parent_function_id = HASH_UNSET;
  lua_Debug parent_context;
  if ((current_context->event == LUA_HOOKRET || current_context->event == LUA_HOOKCALL) && lua_getstack(L, 1, &parent_context)) {
    lua_getinfo(L, "Sln", &parent_context);
    parent_function_id = get_function_id(&parent_context);
  }
  if ((current_context->event == LUA_HOOKLINE && current_function_id != info->line_function_id) || info->has_breakpoints == -1) {
    lua_getfield(L, -1, "breakpoints");  
    const char* source = current_context->event == LUA_HOOKLINE ? current_context->source : parent_context.source;
    if (source[0] == '@') {
      lua_pushstring(L, &source[1]);
      lua_rawget(L, -2);
    } else {
      lua_pushnil(L);
    }
    info->has_breakpoints = !lua_isnil(L, -1) ? 1 : 0;
    // logger("FILE: %s %d\n", current_context->source, info->has_breakpoints);
    lua_pop(L, 2);
  }
  // When we receive a return, for a function is returning TO our currently line'd function, ignore it.
  // Only process returns from a function that we are currently active in.
  if (current_context->event == LUA_HOOKRET && parent_function_id == info->line_function_id)
    return;
  if (current_context->event == LUA_HOOKLINE)
    info->line_function_id = current_function_id;
  do {
    logger("EVENT %6s [C: %u, P: %u, I: %u, L: %u] %s %d %d %d\n", event_name(current_context->event), current_function_id, parent_function_id, info->interacted_function_id, info->line_function_id, current_context->source, current_context->currentline, info->state, info->has_breakpoints);
    if (info->state == STATE_LATCH_FALLING && current_context->event == LUA_HOOKLINE) 
      stop_execution(info, current_context);
    switch (info->state) {
      case STATE_STOPPED: {
        if (!info->nodefd) { // If we are not connected, maintain pause.
          struct sockaddr peer_addr = {0};
          socklen_t peer_addr_len = 0;
          info->nodefd = accept(info->serverfd, (struct sockaddr*)&peer_addr, &peer_addr_len);
          if (info->nodefd == -1) {
            fprintf(stderr, "unable to accept connection %s:%d: %s\n", LUADEBUG_BIND, LUADEBUG_PORT, strerror(errno));
            info->nodefd = 0;
            return;
          }
          info->has_breakpoints = -1; 
          stop_execution(info, current_context);
          lua_sethook(L, lua_debug_server_debughook, LUA_MASKCALL | LUA_MASKRET | LUA_MASKLINE, 0);
        }
      } break;
      case STATE_CONTINUING: break;
      case STATE_STEPPING_OUT: {
        if (current_function_id == info->interacted_function_id && current_context->event == LUA_HOOKRET)
          info->state = STATE_STEPPING;
      } break;
      case STATE_STEPPING_INTO: {
        if (current_context->event == LUA_HOOKCALL && parent_function_id == info->interacted_function_id) {
          lua_getinfo(L, "fS", current_context);
          if (strcmp(current_context->what, "C") == 0) {
            transition_to_c(L, info, current_context, lua_topointer(L, -1));
            info->state = STATE_CONTINUING;
          } else {
            info->state = STATE_STEPPING;
          }
          lua_pop(L, 1);
        }
      } break;
      case STATE_STEPPING_OVER: {
        if (current_context->event == LUA_HOOKLINE && current_function_id == info->interacted_function_id) {
          stop_execution(info, current_context);
        } else if (current_context->event == LUA_HOOKRET) {
          if (is_c_above(L, info) && current_function_id == info->interacted_function_id) {
            transition_to_c(L, info, current_context, NULL);
            info->state = STATE_CONTINUING;
          } else if (current_function_id == info->interacted_function_id) {
            info->state = STATE_STEPPING;
          }
        }
      } break;
      case STATE_STEPPING: {
        if (current_context->event == LUA_HOOKLINE) {
          stop_execution(info, current_context);
        }
        else if (current_context->event == LUA_HOOKRET && is_c_above(L, info) && current_function_id == info->interacted_function_id) {
          transition_to_c(L, info, current_context, NULL);
          info->state = STATE_CONTINUING;
        }
      } break;
      case STATE_RUNNING: {
        if (current_context->event == LUA_HOOKLINE && info->has_breakpoints) {
          lua_getfield(L, -1, "breakpoints");  
          lua_pushstring(L, &current_context->source[1]);
          lua_rawget(L, -2);
          lua_rawgeti(L, -1, current_context->currentline);
          if (lua_toboolean(L, -1))
            stop_execution(info, current_context);
          lua_pop(L, 3);
        }
      } break;
    }
    if (info->nodefd) {
      do {
        logger("BEFORE RECEIVE: %d\n", info->state);
        if (recv_run_command(L, info, info->state == STATE_STOPPED && current_context->event == LUA_HOOKLINE) == 0) {
          logger("BREAK\n");
          break;
        }
        logger("AFTER RECEIVE: %d\n", info->state);
      } while (info->state != STATE_STOPPED);
    }
    logger("STATE: %d %d\n", info->state, STATE_LATCHED);
    if (info->state == STATE_LATCHED) {
      // if we are latched, that means change to paused if we're receiving a return from C, but changed to running if we're calling from C.
      if (current_context->event == LUA_HOOKRET) {
        info->state = STATE_LATCH_FALLING;
      } else {
        lua_debug_server_send(info, "{\"state\":\"running\"}");
        info->state = STATE_RUNNING;
      }
    }
  } while (info->state == STATE_STOPPED && current_context->event == LUA_HOOKLINE);
  if (info->state == STATE_CONTINUING) 
    info->state = STATE_RUNNING;
}

static int lua_debug_command_state(lua_State* L, lua_debug_server_state state, int mask) {
  lua_debug_server_info* info = lua_debug_server_toinfo(L, 1);
  info->state = state;
  if (mask)
    lua_sethook(L, lua_debug_server_debughook, mask, 0);
  info->interacted_function_id = info->line_function_id;
  return 0;
}

static int lua_debug_server_continue(lua_State* L) { 
  lua_debug_server_info* info = lua_debug_server_toinfo(L, 1); 
  return lua_debug_command_state(L, STATE_CONTINUING, LUA_MASKCALL | LUA_MASKRET | (info->has_breakpoints ? LUA_MASKLINE : 0)); 
}
static int lua_debug_server_step_over(lua_State* L) { return lua_debug_command_state(L, STATE_STEPPING_OVER, LUA_MASKLINE | LUA_MASKRET); }
static int lua_debug_server_step_into(lua_State* L) { return lua_debug_command_state(L, STATE_STEPPING_INTO, LUA_MASKCALL | LUA_MASKLINE | LUA_MASKRET); }
static int lua_debug_server_step_out(lua_State* L) { return lua_debug_command_state(L, STATE_STEPPING_OUT, LUA_MASKLINE | LUA_MASKRET); }
static int lua_debug_server_latch(lua_State* L) { return lua_debug_command_state(L, STATE_LATCHED, LUA_MASKCALL | LUA_MASKRET | LUA_MASKLINE); }
static int lua_debug_server_interrupt(lua_State* L) { 
  lua_debug_server_info* info = lua_debug_server_toinfo(L, 1);
  lua_Debug ar;
  lua_getstack(L, 2, &ar);
  lua_getinfo(L, "Sln", &ar);
  stop_execution(info, &ar);
  lua_sethook(L, lua_debug_server_debughook, LUA_MASKCALL | LUA_MASKRET | LUA_MASKLINE, 0);
  return 0;
}
static int lua_debug_server_write(lua_State* L) { lua_debug_server_send(lua_debug_server_toinfo(L, 1), "%s", lua_tostring(L, 2));  return 0; }
static int lua_debug_server_terminate(lua_State* L) { exit(0); return 0; }
static int lua_debug_server_refresh_breakpoints(lua_State* L) { 
  lua_debug_server_info* info = lua_debug_server_toinfo(L, 1); 
  info->has_breakpoints = -1;
}


static int lua_debug_server_disengage(lua_State* L) {
  lua_debug_server_info* info = lua_debug_server_toinfo(L, -1);
  lua_sethook(L, NULL, 0, 0);
  info->state = STATE_RUNNING;
}

static int lua_debug_server_gc(lua_State* L) {
  lua_debug_server_info* info = lua_debug_server_toinfo(L, 1);
  if (info->nodefd) {
    close(info->nodefd);
    info->nodefd = 0;
  }
  if (info->serverfd) {
    close(info->serverfd);
    info->serverfd = 0; 
    lua_sethook(L, NULL, 0, 0);
  }
}

static int lua_debug_server_new(lua_State* L) {
  lua_newtable(L);
  lua_debug_server_info* info = lua_newuserdata(L, sizeof(lua_debug_server_info));
  memset(info, 0, sizeof(lua_debug_server_info));
  lua_rawseti(L, -2, LUADEBUGSERVER_INFOSTRUCT);
  lua_pushvalue(L, -2);
  lua_setmetatable(L, -2);
}

static int lua_debug_server_hook(lua_State* L) {
  lua_debug_server_info* info = lua_debug_server_toinfo(L, -1);
  info->serverfd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in dest_addr = {0};
  dest_addr.sin_family = AF_INET;
  dest_addr.sin_port = htons(LUADEBUG_PORT);
  inet_aton(LUADEBUG_BIND, &dest_addr.sin_addr);
  if (info->serverfd == -1) {
    lua_pushnil(L);
    lua_pushfstring(L, "can't create listening socket: %s", strerror(errno));
    return 2;
  }
  int opt = 1;
  if (setsockopt(info->serverfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == -1 || setsockopt(info->serverfd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt)) == -1) {
    lua_pushnil(L);
    lua_pushfstring(L, "can't setsockopt socket: %s", strerror(errno));
    return 2;
  }
  if (bind(info->serverfd, (struct sockaddr *)&dest_addr, sizeof(dest_addr)) == -1) {
    lua_pushnil(L);
    lua_pushfstring(L, "can't bind socket: %s", strerror(errno));
    return 2;
  }
  if (listen(info->serverfd, 1) == -1) {
    lua_pushnil(L);
    lua_pushfstring(L, "can't listen socket: %s", strerror(errno));
    return 2;
  }
  lua_newtable(L);
  lua_setfield(L, -2, "breakpoints");
  info->state = STATE_STOPPED;
  lua_sethook(L, lua_debug_server_debughook, LUA_MASKCALL | LUA_MASKRET, 0);
  return 0;
}


// Specifically designed for use by C APIs to hook the lua state.
static int lua_debug_open(lua_State* L);
static int luaX_debug(lua_State* L) {
  if (!getenv("LUA_DEBUG") || strlen(getenv("LUA_DEBUG")) == 0 || getuid() != geteuid()) 
    return 0;
  if (lua_debug_open(L) == 2)
    return -1;
  lua_getfield(L, -1, "server");
  lua_debug_server_new(L);
  lua_pushvalue(L, -1);
  lua_setglobal(L, "__debug");
  return lua_debug_server_hook(L) == 0 ? 0 : -1;
}

static int lua_debug_server_variable_index(lua_State* L) {
  int frame = luaL_optinteger(L, 3, 4);
  const char* variable = luaL_checkstring(L, 2);
  lua_Debug ar;
  if (lua_getstack(L, frame, &ar)) {
    for (int i = 1;; i++) {
      const char* name = lua_getlocal(L, &ar, i);
      if (!name)
        break;
      if (strcmp(name, variable) == 0)
        return 1;
      lua_pop(L, 1);
    }
    lua_getinfo(L, "f", &ar);
    for (int i = 1;; i++) {
      const char* name = lua_getupvalue(L, -1, i);
      if (!name)
        break;
      if (strcmp(name, variable) == 0)
        return 1;
      lua_pop(L, 1);
    }
    lua_pop(L, 1);
  }
  lua_getglobal(L, variable);
  return 1;
}

static int lua_debug_server_eval(lua_State* L) {
  int frame = luaL_optinteger(L, 3, 2);
  lua_Debug ar;
  size_t code_length;
  const char* code = luaL_checklstring(L, 2, &code_length);
  if (luaL_loadbuffer(L, code, code_length, "=eval")) {
    lua_pushnil(L);
    lua_pushvalue(L, -2);
    return 2;
  }
  lua_newtable(L);
  lua_pushcfunction(L, lua_debug_server_variable_index);
  lua_setfield(L, -2, "__index");
  lua_pushvalue(L, -1);
  lua_setmetatable(L, -2);
  lua_setupvalue(L, -2, 1); // set _ENV
  if (lua_pcall(L, 0, 1, 0)) {
    lua_pushnil(L);
    lua_pushvalue(L, -2);
    return 2;
  }
  return 1;
}

static int convert_and_trim_top_value(lua_State* L) {
  size_t length;
  const char* str = lua_tolstring(L, -1, &length);
  if (length > 30) {
    char buffer[30];
    memcpy(buffer, str, sizeof(buffer));
    buffer[sizeof(buffer) - 3] = '.';
    buffer[sizeof(buffer) - 2] = '.';
    buffer[sizeof(buffer) - 1] = '.';
    lua_pop(L, 1);
    lua_pushlstring(L, buffer, sizeof(buffer));
  }
}

static int lua_debug_server_traceback(lua_State* L) {
  lua_Debug debug;
  lua_newtable(L);
  for (int i = luaL_optinteger(L, 2, 1) + 1; lua_getstack(L, i, &debug); i++) {
    lua_getinfo(L, "Slnur", &debug);
    lua_newtable(L);
    if (strcmp(debug.what, "main") == 0) {
      lua_pushstring(L, debug.name ? debug.name : debug.what), lua_rawseti(L, -2, 1);
    } else {
      lua_pushstring(L, debug.name ? debug.name : "??"), lua_rawseti(L, -2, 1);
    }
    int top = lua_gettop(L);
    lua_pushliteral(L, "("); 
    for (int i = 1; i <= debug.nparams; i++) {
      if (i > 1)
        lua_pushliteral(L, ", ");
      const char* name = lua_getlocal(L, &debug, i);
      lua_pushstring(L, name);
      lua_pushliteral(L, "=");
      lua_rotate(L, -3, -1);
      convert_and_trim_top_value(L);
    }
    if (debug.isvararg) {
      if (debug.nparams > 0)
        lua_pushliteral(L, ", ");
      lua_pushliteral(L, "...");
      for (int i = -1; lua_getlocal(L, &debug, i); i--) {
        convert_and_trim_top_value(L);
        if (i < -1) {
          lua_pushliteral(L, ", ");
          lua_rotate(L, -2, 1);
        }
      }
    }
    lua_pushliteral(L, ")");
    lua_concat(L, lua_gettop(L) - top);
    lua_rawseti(L, -2, 2);
    lua_pushstring(L, debug.source ? &debug.source[1] : ""), lua_rawseti(L, -2, 3);
    lua_pushinteger(L, debug.currentline), lua_rawseti(L, -2, 4);
    lua_pushstring(L, debug.what ? debug.what : ""), lua_rawseti(L, -2, 5);
    lua_rawseti(L, -2, lua_rawlen(L, -2)+1);
  }
  return 1;
}

// Function designed to be called from inside gdb.
static char stacktrace_buffer[8192];
const char* get_lua_debug_server_traceback(lua_State* L) {
  lua_getglobal(L, "__debug");
  if (!lua_isnil(L, -1)) {
    lua_getfield(L, -1, "json");
    lua_getfield(L, -1, "encode");
    lua_pushcfunction(L, lua_debug_server_traceback);
    lua_call(L, 0, 1);
    lua_pcall(L, 1, 1, 0);
    size_t length;
    const char* json = lua_tolstring(L, -1, &length);
    if (length > sizeof(stacktrace_buffer))
      length = sizeof(stacktrace_buffer);
    memcpy(stacktrace_buffer, json, length);
    stacktrace_buffer[length] = 0;
    lua_pop(L, 2);
    return stacktrace_buffer;
  } 
  lua_pop(L, 1);
  return NULL;
}

static const luaL_Reg lua_debug_server_api[] = {
  { "__gc",          lua_debug_server_gc                         },
  { "continue",      lua_debug_server_continue                   },
  { "interrupt",     lua_debug_server_interrupt                  },
  { "write",         lua_debug_server_write                      },
  { "step_over",     lua_debug_server_step_over                  },
  { "step_into",     lua_debug_server_step_into                  },
  { "step_out",      lua_debug_server_step_out                   },
  { "latch",         lua_debug_server_latch                      },
  { "terminate",     lua_debug_server_terminate                  },
  { "disengage",     lua_debug_server_disengage                  },
  { "traceback",     lua_debug_server_traceback                  },
  { "refresh_breakpoints", lua_debug_server_refresh_breakpoints  },
  { "eval",          lua_debug_server_eval                       },
  { "hook",          lua_debug_server_hook                       },
  { "new",           lua_debug_server_new                        },
  { NULL,            NULL                                        }
};

static int lua_debug_client_sendk(lua_State* L, int status, lua_KContext context) {
  lua_rawgeti(L, 1, 1);
  int fd = lua_tointeger(L, -1);
  lua_pop(L, 1);
  char buffer[1024];
  int length = snprintf(&buffer[sizeof(int)], sizeof(buffer) - sizeof(int), "%s", luaL_checkstring(L, 2));
  *((int*)&buffer[0]) = length;
  length = send(fd, buffer, length + sizeof(int), 0);
  if (length == -1) {  
    lua_pushnil(L);
    lua_pushstring(L, strerror(errno));
    return 2;
  } else if (length == 0)
    return 0;
  lua_pushinteger(L, length);
  return 1;
}
static int lua_debug_client_send(lua_State* L) { return lua_debug_client_sendk(L, 0, 0); }

static int imin(int a, int b) { return a < b ? a : b; }
static int lua_debug_client_recvk(lua_State* L, int status, lua_KContext context) {
  int wait = lua_toboolean(L, 2);
  lua_rawgeti(L, 1, 1);
  int fd = lua_tointeger(L, -1);
  lua_pop(L, 1);
  int length;
  if (context == 0) {
    lua_debug_setblock(fd, wait && !lua_isyieldable(L));
    int result = recv(fd, &length, sizeof(length), 0);
    if (result == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (!wait)
        return 0;
      lua_pushnumber(L, 0.1);
      return lua_yieldk(L, 1, 0, lua_debug_client_recvk);
    } else if (result == 0)  {
      return 0;
    }
    lua_pushstring(L, "");
  } else {
    length = context;
    lua_debug_setblock(fd, wait && !lua_isyieldable(L));
  }
  char buffer[1024];
  int received  = lua_rawlen(L, -1);
  while (received < length) {
    int result = recv(fd, buffer, imin(length - received, sizeof(buffer)), 0);
    if (result == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      lua_pushnumber(L, 0.1);
      return lua_yieldk(L, 1, length, lua_debug_client_recvk);
    } else if (result == 0) {
      return 0;
    }
    received += result;
    lua_pushlstring(L, buffer, result); 
    lua_concat(L, 2);
  }
  return 1;
}
static int lua_debug_client_recv(lua_State* L) { return lua_debug_client_recvk(L, 0, 0); }

static int lua_debug_server_traceback(lua_State* L);
static int lua_debug_client_gc(lua_State* L) {
  lua_rawgeti(L, 1, 1);
  if (!lua_isnil(L, -1)) {
    lua_pop(L, 1);
    close(lua_tointeger(L, -1));
    lua_pushnil(L);
    lua_rawseti(L, 1, 1);
  }
  return 0;
}

static int lua_debug_client_newk(lua_State* L, int status, lua_KContext context) {
  lua_rawgeti(L, -1, 1);
  int fd = lua_tointeger(L, -1);
  lua_pop(L, 1);
  struct sockaddr_in dest_addr = {0};
  dest_addr.sin_family = AF_INET;
  dest_addr.sin_port = htons(LUADEBUG_PORT);
  inet_aton(LUADEBUG_BIND, &dest_addr.sin_addr);
  if (connect(fd, (struct sockaddr*)&dest_addr, sizeof(dest_addr)) == -1) {
    if (errno == EWOULDBLOCK || errno == EAGAIN || errno == EINPROGRESS) {
      lua_pushnumber(L, 0.1);
      return lua_yieldk(L, 1, 0, lua_debug_client_newk);
    } else {
      lua_pushnil(L);
      lua_pushfstring(L, "can't connect: %s", strerror(errno));
      close(fd);
      lua_pushnil(L);
      lua_rawseti(L, -4, 1);
      return 2;
    }
  }
  return 1;
}

static int lua_debug_client_new(lua_State* L) {
  lua_newtable(L);
  lua_pushvalue(L, 1);
  lua_setmetatable(L, -2);
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd == -1) {
    lua_pushnil(L);
    lua_pushfstring(L, "can't create socket: %s", strerror(errno));
    return 2;
  }
  lua_debug_setblock(fd, !lua_isyieldable(L));
  lua_pushinteger(L, fd);
  lua_rawseti(L, -2, 1);
  return lua_debug_client_newk(L, 0, 0);
}


static const luaL_Reg lua_debug_client_api[] = {
  { "__gc",          lua_debug_client_gc         },
  { "new",           lua_debug_client_new        }, // if we're in a coroutine, yield, otherwise block
  { "send",          lua_debug_client_send       }, // treat as if non-blocking, but allow for yield/blocking to send whole message
  { "recv",          lua_debug_client_recv       }, // treat as if non-blocking, but allow for yield/blocking to grab whole message
  { NULL,            NULL                      }
};


int lua_debug_open(lua_State* L) {
  lua_newtable(L);
  luaL_newlib(L, lua_debug_server_api);
  lua_pushvalue(L, -1);
  lua_setfield(L, -2, "__index");
  lua_setfield(L, -2, "server");
  luaL_newlib(L, lua_debug_client_api);
  lua_pushvalue(L, -1);
  lua_setfield(L, -2, "__index");
  lua_setfield(L, -2, "client");
  if (luaL_loadstring(L, "local __debug = ...\n\
local json = { _version = '0.1.2' }\n\
    function __debug.client:connect() local connection = self:new() return connection, connection:recv(true) end\n\
    function __debug.client:step_over() self:send('__debug:step_over()') end\n\
    function __debug.client:step_into() self:send('__debug:step_into()') end\n\
    function __debug.client:step_out() self:send('__debug:step_out()') end\n\
    function __debug.client:latch() self:send('__debug:latch()') end\n\
    function __debug.client:continue() self:send('__debug:continue()') end\n\
    function __debug.client:terminate() self:send('__debug:terminate()') end\n\
    function __debug.client:stacktrace() self:send('__debug:write(__debug.json.encode(__debug:traceback(1)))') return json.decode(assert(self:recv(true))) end\n\
    function __debug.client:print(expr) self:send('local r, err = __debug:eval([[return ' .. expr .. ']]) __debug:write(__debug.json.encode({ value = r, error = err }))') return json.decode(self:recv(true)) end\n\
    function __debug.client:variable(variable) self:send('__debug:write(__debug:variable([[' .. variable .. ']]))') return self:recv(true) end\n\
    function __debug.client:interrupt(nonblock) self:send('__debug:interrupt()') if not nonblock then return self:recv() end end\n\
    function __debug.client:has_breakpoint(file, line) self:send('local f = [[' .. file .. ']] local l = ' .. line .. ' return __debug.breakpoints[f] and __debug.breakpoints[f][l]') end\n\
    function __debug.client:add_breakpoint(file, line) self:send('local f = [[' .. file .. ']] local l = ' .. line .. ' __debug.breakpoints[f] = __debug.breakpoints[f] or {} __debug.breakpoints[f][l] = __debug.breakpoints[f][l] or {} __debug.breakpoints[f][l] = true __debug:refresh_breakpoints()') end\n\
    function __debug.client:remove_breakpoint(file, line) self:send('local f = [[' .. file .. ']] local l = ' .. line .. ' if __debug.breakpoints[f] and __debug.breakpoints[f][l] then __debug.breakpoints[f][l] = nil __debug:refresh_breakpoints() end') end\n\
    function __debug.client:toggle_breakpoint(file, line) self:send('local f = [[' .. file .. ']] local l = ' .. line .. ' if __debug.breakpoints[f] and __debug.breakpoints[f][l] then __debug.breakpoints[f][l] = nil else __debug.breakpoints[f] = __debug.breakpoints[f] or {} __debug.breakpoints[f][l] = __debug.breakpoints[f][l] or {} __debug.breakpoints[f][l] = true end') __debug:refresh_breakpoints() end\n\
    function __debug.client:join() self:send('__debug:disengage()') while true do local result = self:recv(true) if not result then break end end end\n\
local encode\n\
\n\
local escape_char_map = {\n\
  [ '\\\\' ] = '\\\\',\n\
  [ '\"' ] = '\"',\n\
  [ '\\b' ] = 'b',\n\
  [ '\\f' ] = 'f',\n\
  [ '\\n' ] = 'n',\n\
  [ '\\r' ] = 'r',\n\
  [ '\\t' ] = 't',\n\
}\n\
\n\
local escape_char_map_inv = { [ '/' ] = '/' }\n\
for k, v in pairs(escape_char_map) do\n\
  escape_char_map_inv[v] = k\n\
end\n\
\n\
\n\
local function escape_char(c)\n\
  return '\\\\' .. (escape_char_map[c] or string.format('u%04x', c:byte()))\n\
end\n\
\n\
\n\
local function encode_nil(val)\n\
  return 'null'\n\
end\n\
\n\
\n\
local function encode_table(val, stack)\n\
  local res = {}\n\
  stack = stack or {}\n\
\n\
  -- Circular reference?\n\
  if stack[val] then error('circular reference') end\n\
\n\
  stack[val] = true\n\
\n\
  if rawget(val, 1) ~= nil or next(val) == nil then\n\
    -- Treat as array -- check keys are valid and it is not sparse\n\
    local n = 0\n\
    for k in pairs(val) do\n\
      if type(k) ~= 'number' then\n\
        error('invalid table: mixed or invalid key types')\n\
      end\n\
      n = n + 1\n\
    end\n\
    if n ~= #val then\n\
      error('invalid table: sparse array')\n\
    end\n\
    -- Encode\n\
    for i, v in ipairs(val) do\n\
      table.insert(res, encode(v, stack))\n\
    end\n\
    stack[val] = nil\n\
    return '[' .. table.concat(res, ',') .. ']'\n\
\n\
  else\n\
    -- Treat as an object\n\
    for k, v in pairs(val) do\n\
      if type(k) ~= 'string' then\n\
        error('invalid table: mixed or invalid key types')\n\
      end\n\
      table.insert(res, encode(k, stack) .. ':' .. encode(v, stack))\n\
    end\n\
    stack[val] = nil\n\
    return '{' .. table.concat(res, ',') .. '}'\n\
  end\n\
end\n\
\n\
\n\
local function encode_string(val)\n\
  return '\"' .. val:gsub('[%z\1-\31\\\"]', escape_char) .. '\"'\n\
end\n\
\n\
\n\
local function encode_number(val)\n\
  -- Check for NaN, -inf and inf\n\
  if val ~= val or val <= -math.huge or val >= math.huge then\n\
    error(\"unexpected number value '\" .. tostring(val) .. \"'\")\n\
  end\n\
  return string.format('%.14g', val)\n\
end\n\
\n\
\n\
local type_func_map = {\n\
  [ 'nil'     ] = encode_nil,\n\
  [ 'table'   ] = encode_table,\n\
  [ 'string'  ] = encode_string,\n\
  [ 'number'  ] = encode_number,\n\
  [ 'boolean' ] = tostring,\n\
}\n\
\n\
\n\
encode = function(val, stack)\n\
  local t = type(val)\n\
  local f = type_func_map[t]\n\
  if f then\n\
    return f(val, stack)\n\
  end\n\
  error(\"unexpected type '\" .. t .. \"'\")\n\
end\n\
\n\
\n\
function json.encode(val)\n\
  return ( encode(val) )\n\
end\n\
\n\
\n\
-------------------------------------------------------------------------------\n\
-- Decode\n\
-------------------------------------------------------------------------------\n\
\n\
local parse\n\
\n\
local function create_set(...)\n\
  local res = {}\n\
  for i = 1, select('#', ...) do\n\
    res[ select(i, ...) ] = true\n\
  end\n\
  return res\n\
end\n\
\n\
local space_chars   = create_set(' ', '\\t', '\\r', '\\n')\n\
local delim_chars   = create_set(' ', '\\t', '\\r', '\\n', ']', '}', ',')\n\
local escape_chars  = create_set('\\\\', '/', '\\'', 'b', 'f', 'n', 'r', 't', 'u')\n\
local literals      = create_set('true', 'false', 'null')\n\
\n\
local literal_map = {\n\
  [ 'true'  ] = true,\n\
  [ 'false' ] = false,\n\
  [ 'null'  ] = nil,\n\
}\n\
\n\
\n\
local function next_char(str, idx, set, negate)\n\
  for i = idx, #str do\n\
    if set[str:sub(i, i)] ~= negate then\n\
      return i\n\
    end\n\
  end\n\
  return #str + 1\n\
end\n\
\n\
\n\
local function decode_error(str, idx, msg)\n\
  local line_count = 1\n\
  local col_count = 1\n\
  for i = 1, idx - 1 do\n\
    col_count = col_count + 1\n\
    if str:sub(i, i) == '\\n' then\n\
      line_count = line_count + 1\n\
      col_count = 1\n\
    end\n\
  end\n\
  error( string.format('%s at line %d col %d', msg, line_count, col_count) )\n\
end\n\
\n\
\n\
local function codepoint_to_utf8(n)\n\
  -- http://scripts.sil.org/cms/scripts/page.php?site_id=nrsi&id=iws-appendixa\n\
  local f = math.floor\n\
  if n <= 0x7f then\n\
    return string.char(n)\n\
  elseif n <= 0x7ff then\n\
    return string.char(f(n / 64) + 192, n % 64 + 128)\n\
  elseif n <= 0xffff then\n\
    return string.char(f(n / 4096) + 224, f(n % 4096 / 64) + 128, n % 64 + 128)\n\
  elseif n <= 0x10ffff then\n\
    return string.char(f(n / 262144) + 240, f(n % 262144 / 4096) + 128,\n\
                       f(n % 4096 / 64) + 128, n % 64 + 128)\n\
  end\n\
  error( string.format(\"invalid unicode codepoint '%x'\", n) )\n\
end\n\
\n\
\n\
local function parse_unicode_escape(s)\n\
  local n1 = tonumber( s:sub(1, 4),  16 )\n\
  local n2 = tonumber( s:sub(7, 10), 16 )\n\
   -- Surrogate pair?\n\
  if n2 then\n\
    return codepoint_to_utf8((n1 - 0xd800) * 0x400 + (n2 - 0xdc00) + 0x10000)\n\
  else\n\
    return codepoint_to_utf8(n1)\n\
  end\n\
end\n\
\n\
\n\
local function parse_string(str, i)\n\
  local res = ''\n\
  local j = i + 1\n\
  local k = j\n\
\n\
  while j <= #str do\n\
    local x = str:byte(j)\n\
\n\
    if x < 32 then\n\
      decode_error(str, j, 'control character in string')\n\
\n\
    elseif x == 92 then -- Escape\n\
      res = res .. str:sub(k, j - 1)\n\
      j = j + 1\n\
      local c = str:sub(j, j)\n\
      if c == 'u' then\n\
        local hex = str:match('^[dD][89aAbB]%x%x\\\\u%x%x%x%x', j + 1)\n\
                 or str:match('^%x%x%x%x', j + 1)\n\
                 or decode_error(str, j - 1, \"invalid unicode escape in string\")\n\
        res = res .. parse_unicode_escape(hex)\n\
        j = j + #hex\n\
      else\n\
        if not escape_chars[c] then\n\
          decode_error(str, j - 1, \"invalid escape char '\" .. c .. \"' in string\")\n\
        end\n\
        res = res .. escape_char_map_inv[c]\n\
      end\n\
      k = j + 1\n\
\n\
    elseif x == 34 then -- `\"`: End of string\n\
      res = res .. str:sub(k, j - 1)\n\
      return res, j + 1\n\
    end\n\
\n\
    j = j + 1\n\
  end\n\
\n\
  decode_error(str, i, 'expected closing quote for string')\n\
end\n\
\n\
\n\
local function parse_number(str, i)\n\
  local x = next_char(str, i, delim_chars)\n\
  local s = str:sub(i, x - 1)\n\
  local n = tonumber(s)\n\
  if not n then\n\
    decode_error(str, i, \"invalid number '\" .. s .. \"'\")\n\
  end\n\
  return n, x\n\
end\n\
\n\
\n\
local function parse_literal(str, i)\n\
  local x = next_char(str, i, delim_chars)\n\
  local word = str:sub(i, x - 1)\n\
  if not literals[word] then\n\
    decode_error(str, i, \"invalid literal '\" .. word .. \"'\")\n\
  end\n\
  return literal_map[word], x\n\
end\n\
\n\
\n\
local function parse_array(str, i)\n\
  local res = {}\n\
  local n = 1\n\
  i = i + 1\n\
  while 1 do\n\
    local x\n\
    i = next_char(str, i, space_chars, true)\n\
    -- Empty / end of array?\n\
    if str:sub(i, i) == ']' then\n\
      i = i + 1\n\
      break\n\
    end\n\
    -- Read token\n\
    x, i = parse(str, i)\n\
    res[n] = x\n\
    n = n + 1\n\
    -- Next token\n\
    i = next_char(str, i, space_chars, true)\n\
    local chr = str:sub(i, i)\n\
    i = i + 1\n\
    if chr == ']' then break end\n\
    if chr ~= ',' then decode_error(str, i, \"expected ']' or ','\") end\n\
  end\n\
  return res, i\n\
end\n\
\n\
\n\
local function parse_object(str, i)\n\
  local res = {}\n\
  i = i + 1\n\
  while 1 do\n\
    local key, val\n\
    i = next_char(str, i, space_chars, true)\n\
    -- Empty / end of object?\n\
    if str:sub(i, i) == \"}\" then\n\
      i = i + 1\n\
      break\n\
    end\n\
    -- Read key\n\
    if str:sub(i, i) ~= '\"' then\n\
      decode_error(str, i, 'expected string for key')\n\
    end\n\
    key, i = parse(str, i)\n\
    -- Read ':' delimiter\n\
    i = next_char(str, i, space_chars, true)\n\
    if str:sub(i, i) ~= ':' then\n\
      decode_error(str, i, \"expected ':' after key\")\n\
    end\n\
    i = next_char(str, i + 1, space_chars, true)\n\
    -- Read value\n\
    val, i = parse(str, i)\n\
    -- Set\n\
    res[key] = val\n\
    -- Next token\n\
    i = next_char(str, i, space_chars, true)\n\
    local chr = str:sub(i, i)\n\
    i = i + 1\n\
    if chr == \"}\" then break end\n\
    if chr ~= \",\" then decode_error(str, i, \"expected '}' or ','\") end\n\
  end\n\
  return res, i\n\
end\n\
\n\
\n\
local char_func_map = {\n\
  [ '\"' ] = parse_string,\n\
  [ '0' ] = parse_number,\n\
  [ '1' ] = parse_number,\n\
  [ '2' ] = parse_number,\n\
  [ '3' ] = parse_number,\n\
  [ '4' ] = parse_number,\n\
  [ '5' ] = parse_number,\n\
  [ '6' ] = parse_number,\n\
  [ '7' ] = parse_number,\n\
  [ '8' ] = parse_number,\n\
  [ '9' ] = parse_number,\n\
  [ '-' ] = parse_number,\n\
  [ 't' ] = parse_literal,\n\
  [ 'f' ] = parse_literal,\n\
  [ 'n' ] = parse_literal,\n\
  [ '[' ] = parse_array,\n\
  [ '{' ] = parse_object,\n\
}\n\
\n\
\n\
parse = function(str, idx)\n\
  local chr = str:sub(idx, idx)\n\
  local f = char_func_map[chr]\n\
  if f then\n\
    return f(str, idx)\n\
  end\n\
  decode_error(str, idx, \"unexpected character '\" .. chr .. \"'\")\n\
end\n\
\n\
\n\
function json.decode(str)\n\
  if type(str) ~= 'string' then\n\
    error('expected argument of type string, got ' .. type(str))\n\
  end\n\
  local res, idx = parse(str, next_char(str, 1, space_chars, true))\n\
  idx = next_char(str, idx, space_chars, true)\n\
  if idx <= #str then\n\
    decode_error(str, idx, 'trailing garbage')\n\
  end\n\
  return res\n\
end\n\
\n\
\n\
__debug.json = json\n\
__debug.server.json = json\n\
return __debug")) {
    lua_pushnil(L);
    lua_pushvalue(L, -2);
    return 2;
  }
  lua_pushvalue(L, -2);
  if (lua_pcall(L, 1, 0, 0)) {
    lua_pushnil(L);
    lua_pushvalue(L, -2);
    return 2;
  }
  return 1;
}

#endif
