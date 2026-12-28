#pragma once

// Passwords in the macOS Keychain, where Linux has libsecret. An item is named
// by a service and an account. Blocking, and the first call may ask the user.

#ifdef __cplusplus
extern "C" {
#endif

// The password, to be freed with `lava_keychain_free`, or null when there is
// none. `failed` (may be null) tells that from a keychain that would not say.
char *lava_keychain_lookup(const char *service, const char *account, int *failed);
// Whether it was stored; replaces what was there.
int lava_keychain_store(const char *service, const char *account,
                        const char *password, const char *label);
// 1 when an item went, 0 when there was none, -1 when it could not be removed.
int lava_keychain_clear(const char *service, const char *account);
// Overwrites the password before letting go of it.
void lava_keychain_free(char *password);

#ifdef __cplusplus
}
#endif
