local core = require "core"
local command = require "core.command"
local keymap = require "core.keymap"
local DocView = require "core.docview"
local Doc = require "core.doc"
local common = require "core.common"
local style  = require "core.style"
local config  = require "core.config"
local View = require "core.view"
local StatusView = require "core.statusview"

-- General debugger framework.
local model = {
  breakpoints = {},
  skip_files = {},
  backends = {
    gdb = require "plugins.debugger.gdb",
    dap = require "plugins.debugger.dap"
  },
  state = "inactive",
  active = nil
}


function model:has_breakpoint(path, line)
  return self.breakpoints[path] and self.breakpoints[path][line] ~= nil
end

function model:add_breakpoint(path, line)
  if type(line) ~= "number" then return end
  local state = self.state
  if (state ~= "stopped" and state ~= "inactive") then 
    self.active:halt() 
  end
  self.breakpoints[path] = self.breakpoints[path] or { }
  self.breakpoints[path][line] = true
  if state ~= "inactive" then 
    core.add_thread(function()self.active:add_breakpoint(path, line) end)
  end
end

function model:remove_breakpoint(path, line)
  local state = self.state
  if state ~= "stopped" and state ~= "inactive" then self.active:halt() end
  if state ~= "inactive" then 
    core.add_thread(function() self.active:remove_breakpoint(path, line) end)
  end
  if self.breakpoints[path] ~= nil then self.breakpoints[path][line] = nil end
end

function model:start(path, arguments, paused, exited, out, backend)
  assert(path, "requires a path")
  if self.state ~= "inactive" then error("can only start from inactive state") end
  if not backend then
    for k,v in pairs(self.backends) do 
      if v.should_engage(path) then 
        backend = v 
        break 
      end 
    end
  end
  if not backend then error("can't find appropriate backend for " .. path) end
  self.state = "starting"
  self.view_paused = paused
  self.view_exited = exited
  self.view_out = out
  core.add_thread(function()
    self.active = backend.run(path, arguments or {}, function(...) self:out(...) end)
    self.state = "stopped"
    self:apply_config()
    self.active:continue()
    self:running()
  end)
end

function model:attach(terminal, backend, paused, exited, out)
  assert(self.state == "inactive", "can only start from inactive state")
  self.state = "starting"
  self.view_paused = paused
  self.view_exited = exited
  self.view_out = out
  core.add_thread(function()
    self.active = backend.attach(terminal, function(...) self:out(...) end)
    self.state = "stopped"
    self:apply_config()
    self.active:continue()
    self:running()
  end)
end


function model:apply_config()
  for path, lines in pairs(self.breakpoints) do for line in pairs(lines) do self.active:add_breakpoint(path, line) end end
  for i, files in ipairs(self.skip_files) do self.active:skip_file(files) end
end


function model:continue()
  assert(self.state == "stopped", "can only be continued from stopped state, not while " .. self.state)
  core.add_thread(function() self.active:continue() self:running() end)
end

function model:step_into()
  assert(self.state == "stopped", "can only be stepped from stopped state, not while " .. self.state)
  core.add_thread(function() self.active:step_into() self:running() end)
end

function model:step_over()
  assert(self.state == "stopped", "can only be stepped from stopped state, not while " .. self.state)
  core.add_thread(function() self.active:step_over() self:running() end)
end

function model:step_out()
  assert(self.state == "stopped", "can only be stepped from stopped state, not while " .. self.state)
  core.add_thread(function() self.active:step_out() self:running() end)
end

function model:halt()
  assert(self.state == "running", "can only be halted from running state, not while " .. self.state)
  self.state = "stopped"
  core.add_thread(function() 
    self.active:halt() 
    self.view_paused()
  end)
end

function model:terminate()
  assert(self.state ~= "inactive", "can only be terminated from any running state, not while " .. self.state)
  self.state = "inactive"
  core.add_thread(function() 
    self.active:terminate()
    self.view_exited()
    self.active = nil
  end)
end

-- state transition actions to be run within a thread
function model:running()
  self.saved_stacktrace = nil
  self.state = "running"
  if self.active and self.active:yield_until_result() then
    self:stopped()
  else
    self:completed()
  end
end

function model:stopped()
  if self.state ~= "stopped" then
    assert(self.state == "running" or self.state == "starting", "can only be stopped from running or starting state, not while " .. self.state)
    self.state = "stopped"
    self.view_paused()
  end
end

function model:completed()
  assert(self.state == "running" or self.state == "starting", "can only be completed from running state or starting state, not while " .. self.state)
  self.state = "inactive"
  self.view_exited()
  self.active = nil
end

function model:out(line, source)
  if self.view_out then self.view_out(line, source) end
end

function model:frame(idx, callback)
  assert(self.state == "stopped", "can only be completed from stopped state, not while " .. self.state)
  core.add_thread(function() local res = self.active:frame(idx) if callback then callback(res) end end)
end

function model:stacktrace(callback)
  assert(self.state == "stopped", "can only be stack traced from stopped state, not while " .. self.state)
  if self.saved_stacktrace then callback(self.saved_stacktrace) end
  if not self.stack_callbacks then
    self.stack_callbacks = { callback }
    core.add_thread(function()
      local stack = self.active:stacktrace()
      self.saved_stacktrace = stack
      for i,v in ipairs(self.stack_callbacks) do v(stack) end
      self.stack_callbacks = nil
    end)
  else
    table.insert(self.stack_callbacks, callback)
  end
end

function model:print(name, callback)
  assert(self.state == "stopped", "can only be completed from stopped state, not while " .. self.state)
  core.add_thread(function()
    callback(self.active:print(name))
  end)
end

function model:instruction(callback)
  assert(self.state == "stopped", "can only be completed from stopped state, not while " .. self.state)
  core.add_thread(function() callback(self.active:instruction()) end)
end

function model:name() return self.active and self.active:name() end

return model
