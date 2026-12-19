idf_component_register(
    SRCS
        "src/rc_client.c"
        "src/rc_compat.c"
        "src/rc_util.c"
        "src/rc_version.c"
        "src/rapi/rc_api_common.c"
        "src/rapi/rc_api_info.c"
        "src/rapi/rc_api_runtime.c"
        "src/rapi/rc_api_user.c"
        "src/rcheevos/alloc.c"
        "src/rcheevos/condition.c"
        "src/rcheevos/condset.c"
        "src/rcheevos/consoleinfo.c"
        "src/rcheevos/format.c"
        "src/rcheevos/lboard.c"
        "src/rcheevos/memref.c"
        "src/rcheevos/operand.c"
        "src/rcheevos/rc_validate.c"
        "src/rcheevos/richpresence.c"
        "src/rcheevos/runtime.c"
        "src/rcheevos/runtime_progress.c"
        "src/rcheevos/trigger.c"
        "src/rcheevos/value.c"
        "src/rhash/cdreader.c"
        "src/rhash/hash.c"
        "src/rhash/hash_disc.c"
        "src/rhash/hash_rom.c"
        "src/rhash/md5.c"
    INCLUDE_DIRS
        "include"
    PRIV_INCLUDE_DIRS
        "src"
)

target_compile_definitions(${COMPONENT_LIB} PUBLIC
    RC_CLIENT_SUPPORTS_HASH=1
    RC_DISABLE_LUA=1
    RC_NO_THREADS=1
    RC_HASH_NO_ENCRYPTED=1
    RC_HASH_NO_ZIP=1
)

target_compile_definitions(${COMPONENT_LIB} PRIVATE
    fseeko64=fseeko
    ftello64=ftello
)

target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wno-unused-function
    -Wno-unused-parameter
    -Wno-missing-field-initializers
    -Wno-format-truncation
    -Wno-format
    -Wno-error=format
    -Wno-incompatible-pointer-types
)
