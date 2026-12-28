#include "lava_keychain.h"

#if defined(__APPLE__)

#include <Security/Security.h>
#include <stdlib.h>
#include <string.h>

static void set_string(CFMutableDictionaryRef query, CFStringRef key, const char *value) {
  CFStringRef string = CFStringCreateWithCString(NULL, value, kCFStringEncodingUTF8);
  if (string == NULL) return;
  CFDictionarySetValue(query, key, string);
  CFRelease(string);
}

static CFMutableDictionaryRef item(const char *service, const char *account) {
  CFMutableDictionaryRef query = CFDictionaryCreateMutable(
      NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFDictionarySetValue(query, kSecClass, kSecClassGenericPassword);
  set_string(query, kSecAttrService, service);
  set_string(query, kSecAttrAccount, account);
  return query;
}

char *lava_keychain_lookup(const char *service, const char *account, int *failed) {
  CFMutableDictionaryRef query = item(service, account);
  CFDictionarySetValue(query, kSecReturnData, kCFBooleanTrue);
  CFTypeRef found = NULL;
  const OSStatus status = SecItemCopyMatching(query, &found);
  CFRelease(query);
  if (failed) *failed = status != errSecSuccess && status != errSecItemNotFound;
  if (status != errSecSuccess || found == NULL) return NULL;
  const CFIndex length = CFDataGetLength(found);
  char *password = malloc((size_t)length + 1);
  if (password) {
    memcpy(password, CFDataGetBytePtr(found), (size_t)length);
    password[length] = '\0';
  }
  CFRelease(found);
  return password;
}

int lava_keychain_store(const char *service, const char *account,
                        const char *password, const char *label) {
  CFDataRef data = CFDataCreate(NULL, (const UInt8 *)password, (CFIndex)strlen(password));
  if (data == NULL) return 0;
  CFMutableDictionaryRef query = item(service, account);
  CFMutableDictionaryRef change = CFDictionaryCreateMutable(
      NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFDictionarySetValue(change, kSecValueData, data);
  OSStatus status = SecItemUpdate(query, change);
  if (status == errSecItemNotFound) {
    CFDictionarySetValue(query, kSecValueData, data);
    set_string(query, kSecAttrLabel, label);
    status = SecItemAdd(query, NULL);
  }
  CFRelease(change);
  CFRelease(query);
  CFRelease(data);
  return status == errSecSuccess;
}

int lava_keychain_clear(const char *service, const char *account) {
  CFMutableDictionaryRef query = item(service, account);
  const OSStatus status = SecItemDelete(query);
  CFRelease(query);
  if (status == errSecSuccess) return 1;
  return status == errSecItemNotFound ? 0 : -1;
}

void lava_keychain_free(char *password) {
  if (password == NULL) return;
  memset_s(password, strlen(password), 0, strlen(password));
  free(password);
}

#endif
