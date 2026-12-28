local source = arg and arg[1] or "source.bin"
local destination = arg and arg[2] or "copy.bin"

local operation = assert(halite.fs.copy(source, destination, {
    async = true,
    recursive = true,
    overwrite = true,
    create_parents = true,
}))

print("started operation " .. tostring(operation:id()))
local copied, err = halite.util.await(operation, 30)
if copied == nil then
    if type(err) == "table" then
        print("copy failed: " .. err.code .. " " .. err.message)
    else
        print("copy failed: " .. tostring(err))
    end
else
    print("copied " .. source .. " to " .. destination)
end
