#include "halite_archive.hpp"
#include "halite_buffer.hpp"
#include "halite_codecs.hpp"
#include "halite_compression.hpp"
#include "halite_fs.hpp"
#include "halite_hash.hpp"
#include "halite_kv.hpp"
#include "halite_pipe.hpp"
#include "halite_runtime.hpp"
#if defined(HALITE_ENABLE_SODIUM)
    #include "halite_sodium.hpp"
#endif
#if defined(HALITE_ENABLE_SQLITE)
    #include "halite_sqlite.hpp"
#endif

namespace halite
{
    namespace
    {
        void set_function(lua_State* L, const char* name, lua_CFunction function)
        {
            lua_pushcclosure(L, function, 0);
            lua_setfield(L, -2, name);
        }

#if defined(HALITE_ENABLE_SODIUM)
        void set_aead_function(lua_State* L, const char* name, lua_CFunction function, int algorithm)
        {
            lua_pushinteger(L, algorithm);
            lua_pushcclosure(L, function, 1);
            lua_setfield(L, -2, name);
        }

        void push_aead_namespace(lua_State* L, const char* primary, const char* alias, int algorithm)
        {
            lua_createtable(L, 0, 6);
            set_aead_function(L, "nonce", &sodium_aead_nonce, algorithm);
            set_aead_function(L, "key", &sodium_aead_key, algorithm);
            set_aead_function(L, "encrypt", &sodium_aead_encrypt, algorithm);
            set_aead_function(L, "decrypt", &sodium_aead_decrypt, algorithm);
            set_aead_function(L, "encode", &sodium_aead_encode, algorithm);
            set_aead_function(L, "decode", &sodium_aead_decode, algorithm);
            lua_pushvalue(L, -1);
            lua_setfield(L, -3, primary);
            lua_setfield(L, -2, alias);
        }
#endif
    } // namespace

    int module_open(lua_State* L)
    {
        ensure_runtime(L);
        buffer_setup_metatable(L);

        lua_createtable(L, 0, 13);
        lua_pushstring(L, HALITE_VERSION);
        lua_setfield(L, -2, "version");

        push_runtime_module(L);
        lua_setfield(L, -2, "runtime");
        push_util_module(L);
        lua_setfield(L, -2, "util");
        fs_push_module(L);
        lua_setfield(L, -2, "fs");
        kv_push_module(L);
        lua_setfield(L, -2, "kv");
        pipe_push_module(L);
        lua_setfield(L, -2, "pipe");
        hash_push_module(L);
        lua_setfield(L, -2, "hash");
        compression_push_module(L);
        lua_setfield(L, -2, "compression");
        archive_push_module(L);
        lua_setfield(L, -2, "archive");
#if defined(HALITE_ENABLE_SQLITE)
        sqlite_push_module(L);
        lua_setfield(L, -2, "sqlite");
#endif

        lua_createtable(L, 0, 1);
        set_function(L, "new", &buffer_new);
        lua_setfield(L, -2, "buffer");

        lua_createtable(L, 0, 9);
        lua_createtable(L, 0, 2);
        set_function(L, "encode", &json_encode);
        set_function(L, "decode", &json_decode);
        lua_setfield(L, -2, "json");
        lua_createtable(L, 0, 2);
        set_function(L, "encode", &toml_encode);
        set_function(L, "decode", &toml_decode);
        lua_setfield(L, -2, "toml");
        lua_createtable(L, 0, 2);
        set_function(L, "encode", &yaml_encode);
        set_function(L, "decode", &yaml_decode);
        lua_setfield(L, -2, "yaml");
        lua_createtable(L, 0, 2);
        set_function(L, "parse", &xml_parse);
        set_function(L, "encode", &xml_encode);
        lua_setfield(L, -2, "xml");
        lua_createtable(L, 0, 2);
        set_function(L, "encode", &csv_encode);
        set_function(L, "decode", &csv_decode);
        lua_setfield(L, -2, "csv");
        lua_createtable(L, 0, 1);
        set_function(L, "escape", &html_escape);
        lua_setfield(L, -2, "html");
        lua_createtable(L, 0, 2);
        set_function(L, "encode", &form_encode);
        set_function(L, "decode", &form_decode);
        lua_setfield(L, -2, "form");
        lua_createtable(L, 0, 2);
        set_function(L, "encode", &hex_encode);
        set_function(L, "decode", &hex_decode);
        lua_setfield(L, -2, "hex");
        lua_createtable(L, 0, 4);
        set_function(L, "encode", &base64_encode);
        set_function(L, "decode", &base64_decode);
        set_function(L, "xencode", &base64_xencode);
        set_function(L, "xdecode", &base64_xdecode);
        lua_setfield(L, -2, "base64");
        lua_setfield(L, -2, "codecs");

#if defined(HALITE_ENABLE_SODIUM)
        lua_createtable(L, 0, 7);
        set_function(L, "randombytes", &sodium_randombytes);

        lua_createtable(L, 0, 3);
        set_function(L, "blake2b", &sodium_hash_blake2b);
        set_function(L, "sha256", &sodium_hash_sha256);
        set_function(L, "sha512", &sodium_hash_sha512);
        lua_setfield(L, -2, "hash");

        lua_createtable(L, 0, 6);
        set_function(L, "key256", &sodium_hmac_key256);
        set_function(L, "sha256", &sodium_hmac_sha256);
        set_function(L, "key512", &sodium_hmac_key512);
        set_function(L, "sha512", &sodium_hmac_sha512);
        set_function(L, "key512256", &sodium_hmac_key512256);
        set_function(L, "sha512256", &sodium_hmac_sha512256);
        lua_setfield(L, -2, "hmac");

        lua_createtable(L, 0, 3);
        set_function(L, "keypair", &sodium_sign_keypair);
        set_function(L, "sign", &sodium_sign);
        set_function(L, "verify", &sodium_sign_verify);
        lua_setfield(L, -2, "sign");

        lua_createtable(L, 0, 6);
        set_function(L, "keygen", &sodium_secretbox_keygen);
        set_function(L, "nonce", &sodium_secretbox_nonce);
        set_function(L, "encrypt", &sodium_secretbox_encrypt);
        set_function(L, "decrypt", &sodium_secretbox_decrypt);
        set_function(L, "encode", &sodium_secretbox_encode);
        set_function(L, "decode", &sodium_secretbox_decode);
        lua_setfield(L, -2, "secretbox");

        lua_createtable(L, 0, 6);
        set_function(L, "keypair", &sodium_box_keypair);
        set_function(L, "nonce", &sodium_box_nonce);
        set_function(L, "encrypt", &sodium_box_encrypt);
        set_function(L, "decrypt", &sodium_box_decrypt);
        set_function(L, "encode", &sodium_box_encode);
        set_function(L, "decode", &sodium_box_decode);
        lua_setfield(L, -2, "box");

        lua_createtable(L, 0, 4);
        push_aead_namespace(L, "chacha20poly1305", "chachapoly", 0);
        push_aead_namespace(L, "xchacha20poly1305", "xchachapoly", 1);
        push_aead_namespace(L, "aes256gcm", "gcm", 2);
        push_aead_namespace(L, "aegis256", "aegis", 3);
        lua_setfield(L, -2, "aead");

        lua_setfield(L, -2, "sodium");
#endif

        lua_pushvalue(L, -1);
#if defined(LUA_GLOBALSINDEX)
        lua_setfield(L, LUA_GLOBALSINDEX, "halite");
#else
        lua_setglobal(L, "halite");
#endif
        return 1;
    }
} // namespace halite
