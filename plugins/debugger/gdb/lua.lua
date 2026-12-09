

local core = require "core"
local common = require "core.common"
local style  = require "core.style"
local config  = require "core.config"
local json = require "libraries.json"
local libluadebug = require "plugins.debugger.gdb.luadebug"
local luadebug = {}
luadebug.__index = luadebug

function luadebug:should_engage(path) return path and path:find("%.lua$") end
function luadebug:step_into() self.client:step_into() return self:check_result() end
function luadebug:step_over() self.client:step_over() return self:check_result() end
function luadebug:step_out() self.client:step_out() return self:check_result() end
function luadebug:continue() print("WAT CONT") self.client:cont() end
function luadebug:halt() self.client:interrupt() end
function luadebug:terminate() self.client:terminate() end
function luadebug:frame(idx) self.frame_index = idx end
function luadebug:skip_file(file)  end
function luadebug:print(expr) 
  local t = self.client:print(expr) 
  if t.error then return string.format("error: %s", t.error) end
  return t.value or "nil"
end
function luadebug:stacktrace() 
  if not self.saved_lua_stack then
    self.saved_lua_stack = self.client:stacktrace()
  end
  if not self.saved_gdb_stacktrace then
    self.parent.native:halt()
    self.parent.native:yield_until_result()
    self.saved_gdb_stacktrace = self.parent.native:stacktrace()
    self.parent.native:continue()
  end
  local t = {}
  for i,v in ipairs(self.saved_lua_stack) do 
    v[3] = core.root_project():absolute_path(v[3])
    table.insert(t,v) 
  end
  -- excise everything before luadebug.h, and then everything up until lua_p?callk?
  local latch = false
  for i = 1, #self.saved_gdb_stacktrace do
    if latch == 2 then table.insert(t, self.saved_gdb_stacktrace[i]) end
    if latch == 1 and self.saved_gdb_stacktrace[i][1]:find("lua_p?callk?") then latch = 2 end
    if self.saved_gdb_stacktrace[i][3]:find("luadebug.h") then latch = 1 end
  end
  return t
end
function luadebug:instruction() return self.client:stacktrace() end
function luadebug:add_breakpoint(path, line) 
  if not self.breakpoints[path] then self.breakpoints[path] = {} end
  self.breakpoints[path][line] = true
  if self._client then self.client:add_breakpoint(path, line) end
end
function luadebug:remove_breakpoint(path, line)
  if self.breakpoints[path] and self.breakpoints[path][line] then
    if self._client then self.client:remove_breakpoint(path, line) end
    self.breakpoints[path][line] = nil
  end
end

function luadebug:check_result() 
  if not self.client and (not self.last_check or (os.time() - self.last_check >= 1)) then 
    self.last_check = os.time()
    local client, err = libluadebug.client:new(true) 
    self.client = client
    if self.client then
      self.client:recv()
      core.log_quiet("Established connection to lua debugger.")
      for path, v in pairs(self.breakpoints) do for line in pairs(v) do self.client:add_breakpoint(core.root_project():normalize_path(path), line) end end
      self:continue()
      return nil
    end
  end
  local result = self.client and self.client:recv() or nil
  if result then
    if type(result) == 'string' then result = json.decode(result) result.type = "lua" end
    if result then print("RESULT STATE", result.state) end
    if result.state == "paused" then
      if result.context ~= self.saved_context then
        self.saved_lua_stack = nil
        self.saved_context = result.context
      elseif self.saved_lua_stack and result.source then
        self.saved_lua_stack[1] = { self.saved_lua_stack[1][1], self.saved_lua_stack[1][2], result.source, result.line }
      end
    elseif result.state == "transition" then -- returning control to gdb
      self.saved_lua_stack = nil
      self.saved_context = nil
      self.saved_gdb_stacktrace = nil
      self.parent.native:halt()
      self.parent.native:yield_until_result()
      if not result['function'] then -- returning from; stepping out up to the most recent lua_p?callk?
        local most_recent_pcallk = 1
        while true do
          self.parent.native:step_out()
          if most_recent_pcallk == 1 then
            self.client:cont()
          end
          local result = self.parent.native:yield_until_result()
          if result and result.state ~= "stopped" then return result end
          if result and result.state == "stopped" and result.details.frame.func:match("lua_p?callk?") then break end
          most_recent_pcallk = most_recent_pcallk + 1
        end
        self.parent.native:step_out()
        return self.parent.native:yield_until_result()
      else -- stepping into; adding a temporary breakpoint to the function at the specified address
        self.parent.native:cmd("tbreak *" .. result['function'])
        self.parent.native:continue()
        self.client:cont()
      end
    else
      self.saved_lua_stack = nil
    end
  end
  return result
end
function luadebug:name() return "lua" end

function luadebug:modify_start_arguments(args, options)
  if not options.env then options.env = {} end
  options.env["LUA_DEBUG"] = "1"
  return args, options
end

function luadebug.new(parent) return setmetatable({ _client = nil, parent = parent, breakpoints = {} }, luadebug) end

return luadebug
