local sqlite = halite.sqlite
local fs = halite.fs
local util = halite.util

assert(type(sqlite) == "table")
assert(type(sqlite.version) == "string")
assert(sqlite.null ~= nil)
assert(type(sqlite.blob) == "function")

local db = assert(sqlite.open(":memory:"))
assert(db:is_open() == true)
local info = db:info()
assert(info.open == true and info.sqlite_version == sqlite.version)
assert(info.path == ":memory:" and info.read_only == false)
assert(db:exec([[
CREATE TABLE items (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    name TEXT NOT NULL,
    qty INTEGER NOT NULL DEFAULT 0,
    price REAL,
    data BLOB,
    note TEXT
);
CREATE TABLE tags (
    item_id INTEGER NOT NULL REFERENCES items(id),
    tag TEXT NOT NULL
);
]]) == true)

assert(db:escape("") == "")
assert(db:escape("plain") == "plain")
assert(db:escape("O'Reilly") == "O''Reilly")
assert(db:escape("a'b\\c\n") == "a''b\\c\n")
local tricky_text = "it's a 'test' \\ path\nline"
local escaped_tricky = assert(db:escape(tricky_text))
local escaped_row = assert(db:query("SELECT '" .. escaped_tricky .. "' AS value"))
assert(escaped_row[1].value == tricky_text)
local escape_bad, escape_bad_err = db:escape(5)
assert(escape_bad == nil and escape_bad_err == "invalid_argument")
escape_bad, escape_bad_err = db:escape("a\0b")
assert(escape_bad == nil and escape_bad_err == "invalid_argument")

local inserted = assert(db:run("INSERT INTO items (name, qty, price, data, note) VALUES (?, ?, ?, ?, ?)", {
    "alpha", 5, 1.5, sqlite.blob("\0\1\2\255"), sqlite.null,
}))
assert(inserted.changes == 1 and inserted.last_insert_rowid == 1)
local inserted2 = assert(db:run("INSERT INTO items (name, qty, price, note) VALUES (?, ?, ?, ?)", {
    "beta", 2, 3.25, "hello",
}))
assert(inserted2.last_insert_rowid == 2)
local inserted3 = assert(db:run("INSERT INTO items (name, qty, note) VALUES (:name, :qty, :note)", {
    name = "gamma", qty = 7, note = "named",
}))
assert(inserted3.last_insert_rowid == 3)
local inserted4 = assert(db:run("INSERT INTO items (name, qty) VALUES ($name, $qty)", {
    ["$name"] = "delta", ["$qty"] = 4,
}))
assert(inserted4.last_insert_rowid == 4)

local rows = assert(db:query("SELECT id, name, qty, price, data, note FROM items ORDER BY id"))
assert(#rows == 4)
assert(rows[1].id == 1 and rows[1].name == "alpha" and rows[1].qty == 5 and rows[1].price == 1.5)
assert(rows[1].data == "\0\1\2\255")
assert(rows[1].note == sqlite.null)
assert(rows[2].price == 3.25 and rows[2].note == "hello")
assert(rows[2].data == sqlite.null)
assert(rows[3].name == "gamma" and rows[3].qty == 7)
assert(rows[4].name == "delta")

local array_rows = assert(db:query("SELECT id, name FROM items WHERE id = ?", { 1 }, { row_mode = "array" }))
assert(#array_rows == 1 and array_rows[1][1] == 1 and array_rows[1][2] == "alpha")

local none = assert(db:query("SELECT * FROM items WHERE id = ?", { 999 }))
assert(#none == 0)

local typed = assert(db:query("SELECT ? AS a, ? AS b, ? AS c, ? AS d", { sqlite.null, true, false, 2.5 }))
assert(typed[1].a == sqlite.null and typed[1].b == 1 and typed[1].c == 0 and typed[1].d == 2.5)
if math.maxinteger ~= nil then
    local big_integer = math.maxinteger
    local big_row = assert(db:query("SELECT ? AS value", { big_integer }))
    assert(big_row[1].value == big_integer and math.type(big_row[1].value) == "integer")
end

local limited, limited_err = db:query("SELECT id FROM items ORDER BY id", nil, { max_rows = 2 })
assert(limited == nil and limited_err.code == "too_many_rows")

local bad, bad_err = db:query("SELECT ?", {})
assert(bad == nil and bad_err == "invalid_argument")
bad, bad_err = db:query("SELECT :x", { y = 1 })
assert(bad == nil and bad_err == "invalid_argument")
bad, bad_err = db:query("SELECT 1", { [1] = 1, x = 2 })
assert(bad == nil and bad_err == "invalid_argument")
bad, bad_err = db:query("SELEC nope")
assert(bad == nil and bad_err.code == "sql_error" and type(bad_err.message) == "string")
bad, bad_err = db:query("SELECT 1; SELECT 2")
assert(bad == nil and bad_err == "invalid_argument")
bad, bad_err = db:query("   ")
assert(bad == nil and bad_err == "invalid_argument")

assert(db:exec("INSERT INTO tags (item_id, tag) VALUES (1, 'red'); INSERT INTO tags (item_id, tag) VALUES (1, 'round');") == true)
bad, bad_err = db:run("INSERT INTO tags (item_id, tag) VALUES (999, 'ghost')")
assert(bad == nil and bad_err.code == "constraint")
bad, bad_err = db:run("INSERT INTO items (name) VALUES (?)", { sqlite.null })
assert(bad == nil and bad_err.code == "constraint")

local no_fk = assert(sqlite.open(":memory:", { foreign_keys = false }))
assert(no_fk:info().foreign_keys == false)
assert(no_fk:exec("CREATE TABLE parent(id INTEGER PRIMARY KEY); CREATE TABLE child(pid INTEGER REFERENCES parent(id));") == true)
assert(no_fk:run("INSERT INTO child VALUES (?)", { 999 }) ~= nil)
assert(no_fk:close() == true)

local statement = assert(db:prepare("INSERT INTO items (name, qty) VALUES (?, ?)"))
assert(statement:param_count() == 2 and statement:column_count() == 0)
assert(statement:sql() == "INSERT INTO items (name, qty) VALUES (?, ?)")
assert(statement:is_closed() == false)
local run1 = assert(statement:run({ "prep1", 10 }))
assert(run1.changes == 1 and run1.last_insert_rowid == 5)
local run2 = assert(statement:run({ "prep2", 11 }))
assert(run2.last_insert_rowid == 6)

local select_statement = assert(db:prepare("SELECT name, qty FROM items WHERE qty >= ? ORDER BY qty"))
assert(select_statement:param_count() == 1 and select_statement:column_count() == 2)
local selected = assert(select_statement:query({ 10 }))
assert(#selected >= 2 and selected[1].name == "prep1" and selected[1].qty == 10)
assert(select_statement:close() == true)
assert(select_statement:close() == false)
local closed_select, closed_select_err = select_statement:query({ 1 })
assert(closed_select == nil and closed_select_err == "closed")
assert(select_statement:param_count() == 1 and select_statement:column_count() == 2)
assert(statement:close() == true)

local closed_db = assert(sqlite.open(":memory:"))
local open_statement = assert(closed_db:prepare("SELECT 1"))
assert(closed_db:close() == true)
assert(closed_db:close() == false)
assert(closed_db:is_open() == false)
local after_close, after_close_err = closed_db:query("SELECT 1")
assert(after_close == nil and after_close_err == "closed")
local stmt_after, stmt_after_err = open_statement:query()
assert(stmt_after == nil and stmt_after_err == "closed")
assert(open_statement:is_closed() == true)
assert(open_statement:close() == true)

local async_rows = util.await(assert(db:query("SELECT name FROM items WHERE id = ?", { 1 }, { async = true })), 5)
assert(type(async_rows) == "table" and async_rows[1].name == "alpha")
local async_run = util.await(assert(db:run("INSERT INTO items (name, qty) VALUES (?, ?)", { "async-item", 1 }, { async = true })), 5)
assert(type(async_run) == "table" and async_run.changes == 1)
assert(util.await(assert(db:exec("UPDATE items SET qty = qty + 1 WHERE name = 'async-item'", { async = true })), 5) == true)
local async_stmt = assert(db:prepare("SELECT qty FROM items WHERE name = ?"))
local async_stmt_rows = util.await(assert(async_stmt:query({ "async-item" }, { async = true })), 5)
assert(async_stmt_rows[1].qty == 2)
local async_stmt_run = util.await(assert(async_stmt:run({ "unused" }, { async = true })), 5)
assert(type(async_stmt_run) == "table")
async_stmt:close()

local callback_rows = nil
assert(db:query("SELECT name FROM items WHERE id = 2", nil, {
    async = true,
    on_response = function(value)
        callback_rows = value
    end,
}))
local deadline = util.now() + 5
while callback_rows == nil and util.now() < deadline do
    halite.runtime()
end
assert(callback_rows[1].name == "beta")

local callback_err = nil
assert(db:query("SELEC", nil, {
    async = true,
    on_error = function(err)
        callback_err = err
    end,
}))
deadline = util.now() + 5
while callback_err == nil and util.now() < deadline do
    halite.runtime()
end
assert(callback_err.code == "sql_error")

assert(db:exec("BEGIN") == true)
assert(db:run("INSERT INTO items (name) VALUES (?)", { "rolled" }))
assert(db:exec("ROLLBACK") == true)
local rolled = assert(db:query("SELECT COUNT(*) AS n FROM items WHERE name = 'rolled'"))
assert(rolled[1].n == 0)

assert(db:exec("BEGIN IMMEDIATE") == true)
assert(db:run("INSERT INTO items (name) VALUES (?)", { "committed" }))
assert(db:exec("COMMIT") == true)
local committed = assert(db:query("SELECT COUNT(*) AS n FROM items WHERE name = 'committed'"))
assert(committed[1].n == 1)

local auto_rows = util.await(assert(db:query("SELECT 3 AS three", { async = true })), 5)
assert(auto_rows[1].three == 3)
local auto_stmt = assert(db:prepare("SELECT 4 AS four"))
local auto_stmt_rows = util.await(assert(auto_stmt:query({ async = true })), 5)
assert(auto_stmt_rows[1].four == 4)
assert(auto_stmt:run({ row_mode = "array" }) ~= nil)
auto_stmt:close()

local cancel_op = assert(db:query(
    "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 10000000) SELECT count(*) AS n FROM c",
    nil,
    { async = true }
))
if cancel_op:cancel() then
    local cancel_value, cancel_err = util.await(cancel_op, 5)
    assert(cancel_value == nil and cancel_err.code == "closed")
else
    assert(util.await(cancel_op, 5) ~= nil)
end

assert(db:interrupt() == true)
assert(db:close() == true)
assert(db:interrupt() == false)
local closed_escape, closed_escape_err = db:escape("x")
assert(closed_escape == nil and closed_escape_err == "closed")

local root = assert(fs.temp({ directory = true }))
local path = fs.path.join(root, "app.sqlite")
local file_db = assert(sqlite.open(path, { journal_mode = "WAL", busy_timeout_ms = 1000 }))
assert(file_db:exec("CREATE TABLE notes (id INTEGER PRIMARY KEY, body TEXT)") == true)
assert(file_db:run("INSERT INTO notes (body) VALUES (?)", { "persisted" }))
assert(file_db:close() == true)

local reopened = assert(sqlite.open(path, { read_only = true }))
assert(reopened:info().read_only == true)
local notes = assert(reopened:query("SELECT body FROM notes"))
assert(notes[1].body == "persisted")
local ro_write, ro_write_err = reopened:run("INSERT INTO notes (body) VALUES (?)", { "nope" })
assert(ro_write == nil and ro_write_err.code == "read_only")
assert(reopened:close() == true)

local missing_db, missing_err = sqlite.open(fs.path.join(root, "missing.sqlite"), { create = false })
assert(missing_db == nil and missing_err.code == "open_error")
local read_only_missing, read_only_err = sqlite.open(fs.path.join(root, "absent.sqlite"), { read_only = true })
assert(read_only_missing == nil and read_only_err.code == "open_error")

local bad_open, bad_open_err = sqlite.open(path, { journal_mode = "bogus" })
assert(bad_open == nil and bad_open_err == "invalid_argument")
bad_open, bad_open_err = sqlite.open(path, { read_only = "yes" })
assert(bad_open == nil and bad_open_err == "invalid_argument")
bad_open, bad_open_err = sqlite.open("")
assert(bad_open == nil and bad_open_err == "invalid_argument")

local bad_blob, bad_blob_err = sqlite.blob(5)
assert(bad_blob == nil and bad_blob_err == "invalid_argument")

local close_db = assert(sqlite.open(":memory:"))
local pending = assert(close_db:query("SELECT 1 AS x", nil, { async = true }))
assert(close_db:close() == true)
local pending_value, pending_err = util.await(pending, 5)
assert((type(pending_value) == "table" and pending_value[1].x == 1) or (pending_value == nil and pending_err.code == "closed"))

local blob_db = assert(sqlite.open(":memory:"))
assert(blob_db:exec("CREATE TABLE b(x BLOB)") == true)
local binary = "\0\1\2\3\255hello"
assert(blob_db:run("INSERT INTO b VALUES (?)", { sqlite.blob(binary) }))
local blob_row = assert(blob_db:query("SELECT typeof(x) AS t, x FROM b"))
assert(blob_row[1].t == "blob" and blob_row[1].x == binary)
assert(blob_db:close() == true)

local feature_db = assert(sqlite.open(":memory:"))
assert(feature_db:exec("CREATE VIRTUAL TABLE docs USING fts5(body); INSERT INTO docs(body) VALUES ('halite storage');") == true)
local hits = assert(feature_db:query("SELECT body FROM docs WHERE docs MATCH ?", { "halite" }))
assert(hits[1].body == "halite storage")
local math_rows = assert(feature_db:query("SELECT sqrt(9) AS root"))
assert(math_rows[1].root == 3.0)
assert(feature_db:close() == true)

assert(fs.remove(root, { recursive = true }) == true)
print("sqlite tests ok")
