

local core = require "core"
local common = require "core.common"
local style  = require "core.style"
local config  = require "core.config"
local json = require "libraries.json"
local libluadebug, path = require "plugins.debugger.gdb.luadebug"
local luadebug = {}
luadebug.__index = luadebug

function luadebug.new(parent) return setmetatable({ _client = nil, parent = parent, breakpoints = {} }, luadebug) end
function luadebug:name() return "lua" end
function luadebug:should_engage(path) return path and path:find("%.lua$") end
function luadebug:step_into() if self.client then self.state = "stepping_into" self.client:step_into() return self:check_result() end end
function luadebug:step_over() if self.client then self.state = "stepping_over" self.client:step_over() return self:check_result() end end
function luadebug:step_out() if self.client then self.state = "stepping_out" self.client:step_out() return self:check_result() end end
function luadebug:latch()  if self.client then if self.state ~= "latched" then self.state = "latched"  self.client:latch() end end end
function luadebug:continue() if self.client then if self.state ~= "running" then self.state = "running" self.client:continue() end end end
function luadebug:halt() if self.state ~= "halting" and self.state ~= "stopped" then self.state = "halting" if self.client then self.client:interrupt() return self:check_result() end end end
function luadebug:terminate() self.client:terminate() end
function luadebug:frame(idx) self.frame_index = idx end
function luadebug:skip_file(file)  end
function luadebug:print(expr) 
  local t = self.client:print(expr) 
  if t.error then return string.format("error: %s", t.error) end
  return t.value or "nil"
end
local amount = 0
function luadebug:stacktrace() 
  if self.state == "inactive" then return nil end
  if not self.saved_lua_stack then
    if self.parent.native.state == "running" then -- if gdb is continuing, then lua should be running and we can engage directly
      self.saved_lua_stack = self.client:stacktrace()
    else -- if gdb is not running, i.e. we're stopped, we can call our function directly, and get a stack
      self.saved_lua_stack = json.decode(self.parent.native:extract_string(self.parent.native:print("get_lua_debug_server_traceback(L)")))
      amount = amount + 1
    end
  end
  local t = {}
  for i,v in ipairs(self.saved_lua_stack) do 
    v[3] = core.root_project():absolute_path(v[3])
    table.insert(t,v) 
  end
  return t
end

function luadebug:demangle_stack(gdb_stack)
  if self.state == "inactive" then return gdb_stack end
  -- there must be a pcallk somewhere in here for us to bother trying to demangle anything
  local has_pcallk = false
  local has_entrypoint = false
  for i,v in ipairs(gdb_stack) do
    if v[2]:match("%(L=0x%x+%)") then has_entrypoint = true end
    if v[1]:match("lua_pcallk") then has_pcallk = true end
  end
  if not has_pcallk then return gdb_stack end
  local lua_stack = self:stacktrace()
  local breakpointed = self.parent.native.state == "running" and "lua" or "c"
  local gdb_copy = { table.unpack(gdb_stack) }
  local lua_copy = { table.unpack(lua_stack) }
  local frame
  local t = {}
  while #gdb_copy > 0 or #lua_copy > 0 do
    while breakpointed == "lua" do
      frame = table.remove(lua_copy, 1)
      if not frame or frame[5] == "C" then
        while frame and not frame[1]:match("lua_p?callk?") do
          frame = table.remove(gdb_copy, 1)
        end
        breakpointed = "c"
      else
        table.insert(t, frame)
      end
    end
    while breakpointed == "c" do
      if not has_entrypoint then
        while #gdb_copy > 0 do
          local frame = table.remove(gdb_copy, 1)
          if has_entrypoint then table.insert(t, frame) end
          if frame[1]:match("lua_p?callk?") then has_entrypoint = true end
        end
        return t
      end
      local entrypoint_function = nil
      while true do
        local frame = table.remove(gdb_copy, 1)
        if not entrypoint_function then
          table.insert(t, frame)
        end
        if frame and frame[2]:match("%(L=0x%x+%)") then
          entrypoint_function = frame
        elseif not frame or (entrypoint_function and frame[1]:match("lua_p?callk?")) then
          break
        end
      end
      breakpointed = "lua"
    end
  end
  return t
end
function luadebug:instruction() return self.client:stacktrace() end
function luadebug:add_breakpoint(path, line) 
  if not self.breakpoints[path] then self.breakpoints[path] = {} end
  self.breakpoints[path][line] = true
  if self.client then self.client:add_breakpoint(path, line) end
end
function luadebug:remove_breakpoint(path, line)
  if self.breakpoints[path] and self.breakpoints[path][line] then
    if self.client then self.client:remove_breakpoint(path, line) end
    self.breakpoints[path][line] = nil
  end
end

function luadebug:check_result() 
  local result
  if not self.client and (not self.last_check or (os.time() - self.last_check >= 1)) then 
    self.last_check = os.time()
    local client, err = libluadebug.client:new(true) 
    self.client = client
    if self.client then
      result = self.client:recv(true)
      self.parent.native.saved_stacktrace = nil
      core.log_quiet("Established connection to lua debugger.")
      for path, v in pairs(self.breakpoints) do for line in pairs(v) do self.client:add_breakpoint(core.root_project():normalize_path(path), line) end end
      if self.state ~= "halting" then
        self:continue()
        return nil
      end
    end
  elseif self.client then
    result = self.client:recv() or nil
  end
  if result then
    if type(result) == 'string' then result = json.decode(result) result.type = "scripting" end
    if result.state then self.state = result.state end
    if result.state == "stopped" then
      if result.context ~= self.saved_context then
        self.saved_lua_stack = nil
        self.saved_context = result.context
      elseif self.saved_lua_stack and result.source then
        self.saved_lua_stack[1] = { self.saved_lua_stack[1][1], self.saved_lua_stack[1][2], result.source, result.line }
      end
      self.stack_frame = { result.source, result.line, result['function'] }
    elseif result.state == "transition" then -- returning control to gdb
      self.saved_lua_stack = nil
      self.saved_context = nil
      self.parent.native:halt()
      if not result['function'] then -- returning from; stepping out up to the most recent lua_p?callk?, and returning control to gdb
        local output
        while true do
          self.parent.native:step_out()
          result, output = self.parent.native:yield_until_result()
          if result and result.state ~= "stopped" then return result end
          if result and result.state == "stopped" and result.details.frame.func:match("lua_p?callk?") then break end
        end
        self.parent.native:step_out()
      else -- stepping into; adding a temporary breakpoint to the function at the specified address
        self.parent.native:cmd("tbreak *" .. result['function'])
        self.parent.native:continue()
        self.client:continue()
      end
      return self.parent.native:yield_until_result()
    else
      self.saved_lua_stack = nil
    end
  end
  return result
end

function luadebug:prestart_commands()
  self.state = "inactive"
  local inject = not config.plugins.debugger.lua or config.plugins.debugger.lua.inject
  if inject ~= false then
    local has_pcallk = self.parent.native:function_address("lua_pcallk")
    if has_pcallk then
      local has_debug = self.parent.native:function_address("luaX_debug_inject")
      if not has_debug then 
        core.warn("Can't find lua debug library; injecting via shared library.")
      end
      if not has_debug or inject then
        if PLATFORM == "Linux" then
          self.parent.native:add_functional_breakpoint("*lua_pcallk", function(breakpoint)
            self.parent.native:remove_breakpoint(breakpoint)
            self.parent.native:frame(1)
            local L = self.parent.native:print("L")
            if L then
              local version = self.parent.native:print("(double)lua_version(L)")
              local debug_library_path = type(inject) == 'string' and inject or nil
              if not debug_library_path then
                for _, directory in ipairs({ USERDIR, DATADIR }) do
                  debug_library_path = directory .. PATHSEP .. "plugins" .. PATHSEP .. "debugger" .. PATHSEP .. "gdb" .. PATHSEP .. "luadebug" .. version .. ".so"
                  if system.get_file_info(debug_library_path) then break end
                end
              end
              if debug_library_path and system.get_file_info(debug_library_path) then
                has_debug = self.parent.native:print('dlopen("' ..  debug_library_path .. '", 2)')
              else
                core.log_quiet("Unable to find luadebug%s.so; set config.plugins.debuger.lua.inject to a path.", version)
              end
              if has_debug then
                local injection_result = self.parent.native:print('luaX_debug_inject(L)')
                if tonumber(injection_result) == 0 then
                  core.log("Successfully injected lua debug into running program.")
                else
                  core.warn("Error injecting lua debugger into L: %s.", injection_result)
                end
                self.parent.native:continue()
              else
                core.warn("Unable to load debug testing library: %s.", has_debug)
              end
            else
              core.warn("Can't find L variable for injecting lua debugger.")
            end
          end)
        else
          core.warn("Not injecting lua debugging library on Windows. Use luaX_debug manually.")
        end
      else
        core.log_quiet("Lua debugger detects luaX_debug_inject present; not automatically injecting.")
      end
    end
  end
end

function luadebug:modify_start_arguments(args, options)
  if not options.env then options.env = {} end
  options.env["LUA_DEBUG"] = "1"
  return args, options
end


return luadebug
