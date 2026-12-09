
local core = require "core"
local common = require "core.common"
local style  = require "core.style"
local config  = require "core.config"

-- this module is written in such a way that an additional scripting debugger can be placed within gdb as an "scripting" debugger
-- the "native" debugger is gdb itself.
local gdb = { 
  native = {}, 
  scripting = config.plugins.debugger.scripting and require(config.plugins.debugger.scripting) 
}
gdb.__index = gdb
gdb.native.__index = gdb.native

local function chomp(str)
  return str:gsub("[\n\r]+$", "")
end

local function gdb_parse_string(str)
  local offset = 0
  while offset ~= nil do
    offset = str:find('"', offset+1)
    if offset and str:sub(offset - 1, offset - 1) ~= "\\" then
      return str:sub(1, offset - 1):gsub("\\\"", "\""):gsub("\\n", "\n"), offset + 1
    end
  end
end

local gdb_parse_status_attributes
local gdb_parse_status_array

local function gdb_parse_status_value(value)
  if value:sub(1, 1) == "{" then
    return gdb_parse_status_attributes(value:sub(2))
  elseif value:sub(1,1) == "[" then
    return gdb_parse_status_array(value:sub(2))
  elseif value:sub(1,1) == "\"" then
    return gdb_parse_string(value:sub(2))
  end
  return nil
end

gdb_parse_status_array = function(values)
  local array = { }
  local offset = 1
  if values:sub(offset, offset) == "]" then
    return array
  end
  while true do
    local value, length = gdb_parse_status_value(values:sub(offset))
    table.insert(array, value)
    offset = offset + length
    if values:sub(offset, offset) == "," then
      offset = offset + 1
    elseif values:sub(offset, offset) == "]" then
      return array, offset+1
    end
  end
end


gdb_parse_status_attributes = function(attributes)
  local obj = { }
  local offset = 1
  while true do
    local equal_idx = attributes:find("=", offset)
    local attr_name = attributes:sub(offset, equal_idx-1)
    local attr_value, length = gdb_parse_status_value(attributes:sub(equal_idx+1))
    if not length then
      return obj, offset + 1
    end
    obj[attr_name] = attr_value
    offset = length + equal_idx + 1
    if attributes:sub(offset, offset) == "," then
      offset = offset + 1
    else
      return obj, offset+1
    end
  end
  return offset
end

local function gdb_parse_status_line(line)
  line = chomp(line)
  local idx = line:find(",")
  local type = line:sub(1, 1)
  if idx and (type == "*" or type == "=") then
    return type, line:sub(2, idx - 1), gdb_parse_status_attributes(line:sub(idx+1))
  elseif type == "~" then
    return type, gdb_parse_string(line:sub(3))
  elseif type == "&" then
    return type, gdb_parse_string(line:sub(3))
  elseif type == "^" then
    local quote = line:find('"')
    if idx and (not quote or idx < quote) then
      return type, line:sub(2, idx - 1), gdb_parse_status_attributes(line:sub(idx+1))
    else
      return type, line:sub(2)
    end
  else
    return type
  end
end


function gdb:relevant(path) 
  if not path then path = self.stack_frame and self.stack_frame[1] end
  return self.scripting and self.scripting:should_engage(path) and self.scripting or self.native 
end

-- generic methods
function gdb:should_engage(path) return true end
function gdb:step_into() return self:relevant():step_into() end
function gdb:step_over() return self:relevant():step_over() end
function gdb:step_out()  return self:relevant():step_out() end
function gdb:continue()  local path = self.stack_frame and self.stack_frame[1] self.stack_frame = nil return self:relevant(path):continue() end
function gdb:frame(idx) return self:relevant():frame(idx) end
function gdb:skip_file(file) return self:relevant():skip_file(file) end
function gdb:add_breakpoint(path, line) return self:relevant(path):add_breakpoint(path, line) end
function gdb:remove_breakpoint(path, line) return self:relevant(path):remove_breakpoint(path, line) end
function gdb:print(expr) return self:relevant():print(expr) end
function gdb:stacktrace() return self:relevant():stacktrace() end
-- these are the only two that can be called when we are not stopped
function gdb:halt()      return self:relevant():halt() end
function gdb:terminate() return self.native:terminate() end
-- specific gdb internals

function gdb.native.new(parent) return setmetatable({ parent = parent, stderr = "", stdout = "", breakpoints = {} }, gdb.native) end
function gdb.native:check_result(command)
  local stderr = self.parent.running_program and self.parent.running_program:read_stderr()
  if stderr and stderr ~= "" then 
    self.stderr = self.stderr .. stderr
    while true do
      local s,e = self.stderr:find("\n")
      if not s then break end
      self.parent.out(self.stderr:sub(1, s - 1), "stderr")
      self.stderr = self.stderr:sub(e + 1)
    end
  end
  if self.parent.running_program then
    local stdout = self.parent.running_program:read_stdout()
    if stdout == nil then return false end
    if #stdout > 0 then
      print("STDOUT", stdout)
      self.stdout = self.stdout .. stdout
    end
    local s,e = self.stdout:find("\n%(gdb%)")
    if s then
      local output = self.stdout:sub(1, s)
      self.stdout = self.stdout:sub(e + 1)
      local result = { info = {}, type = "gdb" }
      for line in output:gmatch("(.-)\n") do
        local type, category, attributes = gdb_parse_status_line(line)
        if type == "*" then -- state change
          result.state = category
          result.details = attributes
        elseif type == "~" then
          table.insert(result.info, category)
        elseif type == "^" and category == "error" then
          result.error = attributes.msg and attributes.msg or true
        elseif type == "=" and not result.details then
          result.details = attributes
        elseif type == "&" and category then
          result.command = category:gsub("\n$", "")
        end
      end
      if result.state == "stopped" and result.details and result.details.reason and result.details.reason:find("exited") then
        self.parent.running_program:write("quit\n")
        self.parent.running_program:close_stream(0)
        local status
        while not status do
          status = self.parent.running_program:returncode()
          if not status then coroutine.yield(0.1) end
        end
        core.log_quiet("Debugger finished, exit code %d.", status or -1)
        return false
      end
      if not command or result.command == command then return result, output end
    end
  end
  return nil
end

function gdb.native:yield_until_result(command)
  while true do
    local result, output = self:check_result(command)
    if result then return result, output end
    coroutine.yield(0.1)
  end
end

function gdb.native:cmd(command)
  self.parent.running_program:write(command .. "\n")
  local result, output = self:yield_until_result(command) -- specifically the top level one because scripting could affect this
  return result, output
end
function gdb.native:should_engage(path) return true end
function gdb.native:step_into()  return self:cmd("step") end
function gdb.native:step_over()  return self:cmd("next") end
function gdb.native:step_out()   return self:cmd("finish") end
function gdb.native:continue() self.saved_stacktrace = nil self.saved_frame = nil return self:cmd("cont") end
function gdb.native:frame(idx) if idx ~= self.saved_frame then self.saved_frame = idx  return self:cmd("f " .. idx) end end
function gdb.native:skip_file(file) return self:cmd("skip -gfi " .. file) end
function gdb.native:add_breakpoint(path, line)
  local result = self:cmd("b " .. path .. ":" .. line)
  if result.details and result.details.bkpt then
    if not self.breakpoints[path] then self.breakpoints[path] = {} end
    self.breakpoints[path][line] = tonumber(result.details["bkpt"]["number"])
  end
end
function gdb.native:remove_breakpoint(path, line)
  local bp = self.breakpoints[path] and self.breakpoints[path][line]
  if bp then
    self.breakpoints[path][line] = nil
    return self:cmd("d " .. bp)
  end
end
function gdb.native:print(expr)
  local result = self:cmd("p " .. expr)
  if not result or #result.info == 0 then return nil end
  local equals = result.info[1] and result.info[1]:find("=")
  if equals then
    return (result.info[1]:sub(equals+1))
  else
    return (result.info[1])
  end
end

function gdb.native:stacktrace() 
  if self.saved_stacktrace then return self.saved_stacktrace end
  local result = self:cmd("backtrace")
  local stack = { }
  for i,v in ipairs(result.info) do
    local str = string.gsub(v, "[%xx]+ in ", "")
    local s,e = str:find(" at ")
    if not s then
      s,e = str:find(" from ")
    end
    if s then
      local _, _, n, func, args = string.find(str:sub(1, s-1), "#(%d+)%s+(%S+) (.+)")
      local _, _, file, line = string.find(str:sub(e + 1), "([^:]+):?(%d*)")
      table.insert(stack, { func or "??", args or "??", file:gsub("\\n", ""), line and tonumber(line) })
    end
  end
  self.saved_stacktrace = stack
  return stack
end

-- these are the only two that can be called when we are not stopped
function gdb.native:name() return "gdb" end
function gdb.native:halt() self.parent.running_program:interrupt() return self:yield_until_result() end
function gdb.native:terminate() self.parent.running_program:terminate() end
-- end specific scriptings

function gdb:name() return self.stack_frame and self:relevant():name() end

function gdb:instruction()
  return self.stack_frame and table.unpack(self.stack_frame)
end

function gdb:start_arguments(program, arguments, options)
  local args = { "gdb", "-q", "-nx", "--interpreter=mi3", "--args", core.root_project():absolute_path(program), table.unpack(arguments) }
  if not options then options = {} end
  options.cwd = core.root_project().path
  if self.scripting and self.scripting.modify_start_arguments then args, options = self.scripting:modify_start_arguments(args, options) end
  return args, options
end

function gdb:prestart_commands()
  self.native:cmd("set filename-display absolute")
  self.native:cmd("set breakpoint pending on")
  if self.internal and self.internal.prestart_commands then self.internal:prestart_commands() end
end

function gdb.new(program_or_terminal, arguments, out)
  local self = setmetatable({
    running_program = nil,
    command_queue = { },
    breakpoints = { },
    out = out
  }, gdb)  
  self.native = gdb.native.new(self)
  self.scripting = gdb.scripting and gdb.scripting.new(self)
  if type(program_or_terminal) == "string" then
    local args, options = gdb:start_arguments(program_or_terminal, arguments)
    core.log_quiet("Running " .. table.concat(args, " "))
    self.running_program = process.start(args, options)
  else
    core.log_quiet("Attaching debugger to terminal...")
    self.running_program = program_or_terminal
  end
  self.native:yield_until_result() -- get debug info
  self.native:cmd("start") -- this should set a temporary breakpoint on main
  self.native:yield_until_result() -- wait until we hit that breakpoint, then we're ready to go
  self:prestart_commands()
  return self
end

function gdb:yield_until_result() 
  while true do
    local result, output = (self.scripting and self.scripting:check_result())
    if not result then result, output = self.native:check_result() end
    if result ~= nil then 
      if type(result) == 'table' then
        if result.type == "gdb" and result.state == "stopped" and result.details then
          if not self.stack_frame or result.details.reason ~= "end-stepping-range" or self.stack_frame[1] ~= result.details.frame.file or self.stack_frame[3] ~= result.details.frame.func then
            self.native.saved_stacktrace = nil
            self.native.saved_frame = nil 
          elseif self.native.saved_stacktrace then
            self.native.saved_stacktrace[1][4] = tonumber(result.details.frame.line)
          end
          self.stack_frame = {
            result.details.frame.file,
            tonumber(result.details.frame.line),
            result.details.frame.func
          }
        elseif result.type == "lua" and result.source then
          self.stack_frame = { result.source, result.line }
        end
      end
      return result, output
    end
    coroutine.yield(0.01)
  end
end
function gdb.run(program, arguments, out) return gdb.new(program, arguments, out) end
function gdb.attach(terminal, out)  return gdb.new(terminal, nil, out) end


return gdb
