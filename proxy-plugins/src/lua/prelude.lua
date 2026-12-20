local raw, encode, decode = ...

local callbacks, tokens = {}, 0
local function register(fn)
    assert(type(fn) == "function", "a function is expected")
    tokens = tokens + 1
    callbacks[tokens] = fn
    return tokens
end

local ABSENT = -1
local errors = { [-1] = "not found", [-2] = "no longer valid", [-3] = "invalid argument", [-4] = "permission denied" }
local function check(status, what)
    if status < 0 then
        error(what .. ": " .. (errors[status] or status), 3)
    end
    return status
end

local function pack(args)
    if not args then
        return nil
    end
    local parts, count = {}, 0
    for key, value in pairs(args) do
        parts[#parts + 1] = string.pack("<s4s4", tostring(key), tostring(value))
        count = count + 1
    end
    return string.pack("<I4", count) .. table.concat(parts)
end

local function read(what, status, bytes)
    if status == ABSENT then
        return nil
    end
    check(status, what)
    return decode(bytes)
end

local Player = {}
local players = setmetatable({}, { __mode = "v" })

local function player(handle)
    if not handle or handle <= 0 then
        return nil
    end
    local found = players[handle]
    if not found then
        found = setmetatable({ handle = handle }, Player)
        players[handle] = found
    end
    return found
end

local function text(name, fn)
    return function(self)
        local status, value = fn(rawget(self, "handle"))
        if status == ABSENT then
            return nil
        end
        check(status, name)
        return value
    end
end

local properties = {
    name = text("name", function(handle) return raw.player_name(handle) end),
    uuid = text("uuid", function(handle) return raw.player_uuid(handle) end),
    server = text("server", function(handle) return raw.player_server(handle) end),
    address = text("address", function(handle) return raw.player_address(handle) end),
    ping = function(self)
        local status = raw.player_ping(rawget(self, "handle"))
        return status >= 0 and status or nil
    end,
}

function Player:__index(key)
    local method = Player[key]
    if method then
        return method
    end
    local property = properties[key]
    return property and property(self) or nil
end

function Player:send(message, args)
    check(raw.player_send(self.handle, message, pack(args)), "send")
end

function Player:action_bar(message, args)
    check(raw.player_action_bar(self.handle, message, pack(args)), "action_bar")
end

function Player:title(title, subtitle, fade_in, stay, fade_out)
    local status = raw.player_title(self.handle, title or "", subtitle or "", fade_in or -1, stay or -1, fade_out or -1)
    check(status, "title")
end

function Player:kick(reason, args)
    check(raw.player_kick(self.handle, reason, pack(args)), "kick")
end

function Player:connect(server)
    check(raw.player_connect(self.handle, server), "connect")
end

function Player:transfer(host, port)
    check(raw.player_transfer(self.handle, host, port or 25565), "transfer")
end

function Player:has_permission(node)
    return check(raw.player_has_permission(self.handle, node), node) == 1
end

function Player:setting(field)
    local status, value = raw.player_setting_str(self.handle, field)
    if status >= 0 then
        return value
    end
    status, value = raw.player_setting_i64(self.handle, field)
    return status == 0 and value or nil
end

function Player:get_data(key, default)
    local status, value = raw.data_get_str(self.handle, key)
    if status == ABSENT then
        return default
    end
    check(status, key)
    return value
end

function Player:set_data(key, value)
    if value == nil then
        check(raw.data_remove(self.handle, key), key)
    else
        check(raw.data_set_str(self.handle, key, tostring(value)), key)
    end
end

function Player:bossbar(id, spec)
    check(raw.hud_bossbar_show(self.handle, id, encode(spec)), "bossbar")
end

function Player:hide_bossbar(id)
    check(raw.hud_bossbar_hide(self.handle, id), "hide_bossbar")
end

function Player:sidebar(spec)
    if spec == nil then
        check(raw.hud_sidebar_clear(self.handle), "sidebar")
    else
        check(raw.hud_sidebar(self.handle, encode(spec)), "sidebar")
    end
end

function Player:tab_list(spec)
    check(raw.hud_tab_list(self.handle, encode(spec)), "tab_list")
end

local Event = {}

function Event:__index(key)
    local method = Event[key]
    if method then
        return method
    end
    local ctx = rawget(self, "ctx")
    if key == "player" then
        return player(raw.event_player(ctx))
    end
    if key == "cancelled" then
        return read(key, raw.event_get(ctx, key)) == true
    end
    return read(key, raw.event_get(ctx, key))
end

function Event:__newindex(key, value)
    if key == "cancelled" then
        check(raw.event_cancel(self.ctx, value and 1 or 0), key)
    else
        check(raw.event_set(self.ctx, key, encode(value)), key)
    end
end

function Event:cancel(reason)
    if reason then
        self.reason = reason
    end
    check(raw.event_cancel(self.ctx, 1), "cancel")
end

function Event:fields()
    return read("fields", raw.event_get(self.ctx, ""))
end

local Command = {}

function Command:__index(key)
    local method = Command[key]
    if method then
        return method
    end
    local ctx = rawget(self, "ctx")
    if key == "sender" then
        local status, name = raw.command_source_name(ctx)
        check(status, key)
        return name
    end
    if key == "console" then
        return raw.command_is_console(ctx) == 1
    end
    if key == "player" then
        return player(raw.event_player(ctx))
    end
    if key == "args" then
        return read(key, raw.command_args(ctx))
    end
end

function Command:reply(message, args)
    check(raw.command_reply(self.ctx, message, pack(args)), "reply")
end

function Command:arg(name)
    local args = read("args", raw.command_args(self.ctx))
    return args and args[name]
end

local priorities = { lowest = 0, low = 1, normal = 2, high = 3, highest = 4 }

local core = { register = register, check = check, pack = pack, read = read, player = player, Player = Player }

basalt = { raw = raw, log = {} }

function basalt.on(name, options, fn)
    if type(options) == "function" then
        options, fn = {}, options
    end
    local token = register(function(ctx) fn(setmetatable({ ctx = ctx }, Event)) end)
    if name == "plugin.enable" or name == "plugin.disable" then
        check(raw.event_on(name, 2, register(function() fn() end)), name)
    elseif options.watch then
        check(raw.event_watch(name, token), name)
    else
        local priority = priorities[options.priority or "normal"] or error("unknown priority", 2)
        check(raw.event_on(name, priority, token), name)
    end
end

function basalt.command(spec, options, fn)
    if type(options) == "function" then
        options, fn = {}, options
    end
    local token = register(function(ctx) fn(setmetatable({ ctx = ctx }, Command)) end)
    check(raw.command_register(spec, options.permission, token), spec)
end

local Task = {}
Task.__index = Task

function Task:cancel()
    raw.task_cancel(self.handle)
end

function basalt.after(ticks, fn)
    return setmetatable({ handle = check(raw.task_after(ticks, register(function() fn() end)), "after") }, Task)
end

function basalt.every(ticks, fn)
    return setmetatable({ handle = check(raw.task_every(ticks, ticks, register(function() fn() end)), "every") }, Task)
end

function basalt.player(name)
    return player(raw.player_by_name(name))
end

function basalt.players(server)
    local handles
    if server then
        local _
        _, handles = raw.players_on(server)
    else
        local _
        _, handles = raw.players_online()
    end
    for index, handle in ipairs(handles) do
        handles[index] = player(handle)
    end
    return handles
end

function basalt.broadcast(message, args)
    check(raw.players_broadcast(message, pack(args)), "broadcast")
end

function basalt.servers()
    local status, names = raw.servers_list()
    check(status, "servers")
    local list = {}
    for name in string.gmatch(names, "[^\n]+") do
        list[#list + 1] = name
    end
    return list
end

function basalt.server_address(name)
    local status, address = raw.server_address(name)
    if status == ABSENT then
        return nil
    end
    check(status, name)
    return address
end

function basalt.count(server)
    return raw.players_count(server or "")
end

function basalt.translate(key, args)
    local status, value = raw.translate(key, pack(args))
    check(status, key)
    return value
end

function basalt.permission(who, node, context)
    local status = raw.permission_check(who, node, context and encode(context) or nil)
    check(status, node)
    return status == 1
end

basalt.config = setmetatable({}, {
    __index = function(_, key)
        return read(key, raw.config_value(key))
    end,
    __call = function(_, key, default)
        local value = read(key, raw.config_value(key))
        if value == nil then
            return default
        end
        return value
    end,
})

basalt.store = setmetatable({}, {
    __index = function(_, key)
        return read(key, raw.store_get(key))
    end,
    __newindex = function(_, key, value)
        check(raw.store_set(key, encode(value)), key)
    end,
})

for level, name in ipairs({ "debug", "info", "warn", "error" }) do
    basalt.log[name] = function(message)
        raw.log(level - 1, tostring(message))
    end
end

return function(token, ctx)
    local fn = callbacks[token]
    if fn then
        fn(ctx)
    end
end, core
