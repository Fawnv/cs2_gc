#include "native_mod_api.h"

/* Compiled as C to keep the public SDK header usable from C projects. */
int csforge_native_abi_c_check(void)
{
    CsforgeNativeHostV1 host = { 0 };
    CsforgeNativeModV1 mod = { 0 };
    CsforgeNativeModGetApiV1 getApi = 0;
    host.struct_size = (uint32_t)sizeof(host);
    host.abi_version = CSFORGE_NATIVE_HOST_ABI_V1;
    mod.struct_size = (uint32_t)sizeof(mod);
    mod.abi_version = CSFORGE_NATIVE_MOD_ABI_V1;
    (void)getApi;
    return (int)(sizeof(host) + sizeof(mod));
}
