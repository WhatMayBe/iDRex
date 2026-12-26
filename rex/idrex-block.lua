-- Registers the iDRex block plugin (Doom as a Rex block) with the Rex server
-- that reads this config. Installed by `make install`, which fills in the
-- binary's path. Enable it on the machine whose Rex server runs the game:
--
--   echo 'require("idrex-block")' >> ~/.config/rex/init.lua
--   rex config reload
--
-- Then use "iDRex: Play in Block…" from the Command Palette (needs
-- require("idrex") too), or create a block of flavor
-- io.github.whatmaybe.idrex.doom directly.
rex.plugin {
  name    = "idrex",
  command = { "@BINDIR@/idrex-block" },
}
