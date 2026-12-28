local path = arg and arg[1] or "inventory.sqlite"
local db = assert(halite.sqlite.open(path, { journal_mode = "wal" }))

assert(db:exec([[
CREATE TABLE IF NOT EXISTS items (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    name TEXT NOT NULL UNIQUE,
    qty INTEGER NOT NULL DEFAULT 0
);
]]))

local existing = assert(db:query("SELECT id FROM items WHERE name = ?", { "halite" }))
if #existing == 0 then
    local inserted = assert(db:run("INSERT INTO items (name, qty) VALUES (?, ?)", { "halite", 10 }))
    print("inserted row " .. tostring(inserted.last_insert_rowid))
end

local items = assert(db:query("SELECT id, qty, name FROM items ORDER BY id"))
for i = 1, #items do
    local item = items[i]
    print(item.id .. ": " .. item.name .. " x" .. tostring(item.qty))
end

local batch = assert(db:prepare("INSERT OR IGNORE INTO items (name, qty) VALUES (?, ?)"))
assert(batch:run({ "selenite", 5 }))
batch:close()
assert(db:close())
