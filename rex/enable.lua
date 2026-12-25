
-- Load iDRex when installed. Surface errors inside an installed module.
do
  local ok, err = pcall(require, "idrex")
  if not ok and not tostring(err):match("module '?idrex'? not found:") then
    error(err, 0)
  end
end
