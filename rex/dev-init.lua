-- Development config for testing idrex-block against an isolated Rex server
-- (`make block-server`). Loads the plugin binary built in this checkout.
local source = debug.getinfo(1, "S").source
if source:sub(1, 1) == "@" then source = source:sub(2) end
local repo = (source:match("(.*/)") or "./") .. "../"

rex.plugin {
  name    = "idrex",
  command = { repo .. "idrex-block" },
}
