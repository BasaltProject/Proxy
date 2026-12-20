local raw, encode, decode, core = ...
local check, read, register = core.check, core.read, core.register
local Player = core.Player

function basalt.register_server(name, host, port, like)
    local status, reason = raw.servers_register(name, host, port, like or "")
    if status == -3 then
        error("register_server: " .. (reason or "invalid"), 2)
    end
    check(status, "register_server")
end

function basalt.unregister_server(name)
    check(raw.servers_unregister(name), "unregister_server")
end

function basalt.ping_server(name, on_answer)
    local token = register(function(ctx)
        on_answer(read("ping", raw.value_result(ctx)))
    end)
    return check(raw.servers_ping(name, token), "ping_server")
end

function basalt.run_console(line)
    return check(raw.console_run(line), "run_console") == 1
end

function Player:chat(text)
    check(raw.player_chat(self.handle, text), "chat")
end

basalt.antibot = {}

function basalt.antibot.verify(name)
    check(raw.antibot_verify(name), "antibot verify")
end

function basalt.antibot.unverify(name)
    check(raw.antibot_unverify(name), "antibot unverify")
end

function basalt.antibot.is_verified(name)
    return check(raw.antibot_is_verified(name), "antibot is_verified") == 1
end

function basalt.antibot.ban(address)
    check(raw.antibot_ban(address), "antibot ban")
end

function basalt.antibot.unban(address)
    local status = raw.antibot_unban(address)
    if status ~= -1 then
        check(status, "antibot unban")
    end
end

basalt.channels = {}

function basalt.channels.register(name)
    check(raw.network_channel_register(name), name)
end

function basalt.channels.unregister(name)
    check(raw.network_channel_unregister(name), name)
end

function basalt.channels.on_message(filter, fn)
    if type(filter) == "function" then
        filter, fn = nil, filter
    end
    local token = register(function(ctx)
        local message = read("message", raw.network_message_get(ctx))
        message.player = basalt.player(message.player_name)
        fn(message)
    end)
    check(raw.network_message_on(filter, token), "on_message")
end

function Player:send_message(channel, data, toward_client)
    check(raw.network_message_send(self.handle, channel, data, toward_client and 1 or 0), channel)
end
