#include "vault_crypto.h"

#include <Preferences.h>
#include <esp_system.h>
#include <mbedtls/gcm.h>
#include <mbedtls/md.h>
#include <mbedtls/pkcs5.h>

static constexpr size_t WRAP_SALT_SIZE = 16;
static constexpr size_t WRAP_NONCE_SIZE = 12;
static constexpr size_t WRAP_TAG_SIZE = 16;
static constexpr char WRAP_AAD[] = "SecureKeyVK1";

static uint8_t vaultKey[VAULT_KEY_SIZE] = {0};
static uint8_t pendingVaultKey[VAULT_KEY_SIZE] = {0};
static bool vaultUnlocked = false;
static bool legacyKey = false;
static bool migrationPending = false;
static bool wrapperNeedsRewrap = false;

void vaultCryptoClear(void *buffer, size_t length) {
  if (!buffer || length == 0) return;
  volatile uint8_t *bytes = static_cast<volatile uint8_t *>(buffer);
  while (length--) *bytes++ = 0;
}

static bool deriveKey(const char *passphrase, const uint8_t *salt,
                      size_t saltLength, uint8_t output[VAULT_KEY_SIZE],
                      const char *operation, unsigned iterations) {
  if (!passphrase || !passphrase[0] || !salt) return false;
  const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  if (!md) return false;
  mbedtls_md_context_t context;
  mbedtls_md_init(&context);
  bool ok = mbedtls_md_setup(&context, md, 1) == 0;
  uint32_t startedUs = micros();
  if (ok) {
    ok = mbedtls_pkcs5_pbkdf2_hmac(
      &context,
      reinterpret_cast<const unsigned char *>(passphrase), strlen(passphrase),
      salt, saltLength, iterations, VAULT_KEY_SIZE, output) == 0;
  }
  mbedtls_md_free(&context);
  Serial.printf("[PROFILE] %s PBKDF2: %lu ms (%u iterations)\n",
                operation, (unsigned long)((micros() - startedUs) / 1000UL),
                iterations);
  return ok;
}

static bool loadLegacySalt(uint8_t salt[VAULT_SALT_SIZE]) {
  Preferences prefs;
  if (!prefs.begin("skset", false)) return false;
  size_t length = prefs.getBytesLength("v_salt");
  if (length == VAULT_SALT_SIZE) {
    bool ok = prefs.getBytes("v_salt", salt, VAULT_SALT_SIZE) == VAULT_SALT_SIZE;
    prefs.end();
    return ok;
  }
  esp_fill_random(salt, VAULT_SALT_SIZE);
  size_t written = prefs.putBytes("v_salt", salt, VAULT_SALT_SIZE);
  prefs.end();
  return written == VAULT_SALT_SIZE;
}

static bool wrappedKeyExists() {
  Preferences prefs;
  if (!prefs.begin("skset", true)) return false;
  bool exists = prefs.getBytesLength("v_wrap_s") == WRAP_SALT_SIZE &&
                prefs.getBytesLength("v_wrap_n") == WRAP_NONCE_SIZE &&
                prefs.getBytesLength("v_wrap_t") == WRAP_TAG_SIZE &&
                prefs.getBytesLength("v_wrap_c") == VAULT_KEY_SIZE;
  prefs.end();
  return exists;
}

static bool wrapKeyWithPin(const char *pin, const uint8_t key[VAULT_KEY_SIZE]) {
  uint8_t salt[WRAP_SALT_SIZE], nonce[WRAP_NONCE_SIZE];
  uint8_t tag[WRAP_TAG_SIZE], ciphertext[VAULT_KEY_SIZE];
  uint8_t wrappingKey[VAULT_KEY_SIZE] = {0};
  esp_fill_random(salt, sizeof(salt));
  esp_fill_random(nonce, sizeof(nonce));
  bool ok = deriveKey(pin, salt, sizeof(salt), wrappingKey, "wrap-key",
                      VAULT_KDF_ITERATIONS);

  uint32_t gcmStartedUs = micros();
  if (ok) {
    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    ok = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, wrappingKey, 256) == 0;
    if (ok) {
      ok = mbedtls_gcm_crypt_and_tag(
        &gcm, MBEDTLS_GCM_ENCRYPT, sizeof(ciphertext), nonce, sizeof(nonce),
        reinterpret_cast<const uint8_t *>(WRAP_AAD), strlen(WRAP_AAD),
        key, ciphertext, sizeof(tag), tag) == 0;
    }
    mbedtls_gcm_free(&gcm);
  }
  Serial.printf("[PROFILE] wrap-key AES-GCM: %lu ms\n",
                (unsigned long)((micros() - gcmStartedUs) / 1000UL));

  if (ok) {
    Preferences prefs;
    ok = prefs.begin("skset", false);
    if (ok) {
      ok = prefs.putBytes("v_wrap_s", salt, sizeof(salt)) == sizeof(salt) &&
           prefs.putBytes("v_wrap_n", nonce, sizeof(nonce)) == sizeof(nonce) &&
           prefs.putBytes("v_wrap_t", tag, sizeof(tag)) == sizeof(tag) &&
           prefs.putBytes("v_wrap_c", ciphertext, sizeof(ciphertext)) == sizeof(ciphertext);
      prefs.end();
    }
  }
  vaultCryptoClear(wrappingKey, sizeof(wrappingKey));
  vaultCryptoClear(ciphertext, sizeof(ciphertext));
  return ok;
}

static bool decryptWrappedKey(const uint8_t wrappingKey[VAULT_KEY_SIZE],
                              const uint8_t nonce[WRAP_NONCE_SIZE],
                              const uint8_t tag[WRAP_TAG_SIZE],
                              const uint8_t ciphertext[VAULT_KEY_SIZE],
                              uint8_t output[VAULT_KEY_SIZE]) {
  mbedtls_gcm_context gcm;
  mbedtls_gcm_init(&gcm);
  bool ok = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, wrappingKey, 256) == 0;
  if (ok) {
    ok = mbedtls_gcm_auth_decrypt(
      &gcm, VAULT_KEY_SIZE, nonce, WRAP_NONCE_SIZE,
      reinterpret_cast<const uint8_t *>(WRAP_AAD), strlen(WRAP_AAD),
      tag, WRAP_TAG_SIZE, ciphertext, output) == 0;
  }
  mbedtls_gcm_free(&gcm);
  return ok;
}

static bool unwrapKeyWithPin(const char *pin, uint8_t output[VAULT_KEY_SIZE]) {
  uint8_t salt[WRAP_SALT_SIZE], nonce[WRAP_NONCE_SIZE];
  uint8_t tag[WRAP_TAG_SIZE], ciphertext[VAULT_KEY_SIZE];
  uint8_t wrappingKey[VAULT_KEY_SIZE] = {0};
  Preferences prefs;
  if (!prefs.begin("skset", true)) return false;
  bool ok = prefs.getBytes("v_wrap_s", salt, sizeof(salt)) == sizeof(salt) &&
            prefs.getBytes("v_wrap_n", nonce, sizeof(nonce)) == sizeof(nonce) &&
            prefs.getBytes("v_wrap_t", tag, sizeof(tag)) == sizeof(tag) &&
            prefs.getBytes("v_wrap_c", ciphertext, sizeof(ciphertext)) == sizeof(ciphertext);
  prefs.end();
  if (ok) ok = deriveKey(pin, salt, sizeof(salt), wrappingKey, "unwrap-key",
                         VAULT_KDF_ITERATIONS);

  uint32_t gcmStartedUs = micros();
  if (ok) ok = decryptWrappedKey(wrappingKey, nonce, tag, ciphertext, output);
  Serial.printf("[PROFILE] unwrap-key AES-GCM: %lu ms\n",
                (unsigned long)((micros() - gcmStartedUs) / 1000UL));

  if (!ok) {
    vaultCryptoClear(output, VAULT_KEY_SIZE);
    vaultCryptoClear(wrappingKey, sizeof(wrappingKey));
    ok = deriveKey(pin, salt, sizeof(salt), wrappingKey, "legacy-unwrap-key",
                   VAULT_LEGACY_KDF_ITERATIONS);
    if (ok) ok = decryptWrappedKey(wrappingKey, nonce, tag, ciphertext, output);
    if (ok) wrapperNeedsRewrap = true;
    Serial.printf("[PROFILE] legacy wrapper fallback: ok=%d\n", ok ? 1 : 0);
  }
  vaultCryptoClear(wrappingKey, sizeof(wrappingKey));
  vaultCryptoClear(ciphertext, sizeof(ciphertext));
  if (!ok) vaultCryptoClear(output, VAULT_KEY_SIZE);
  return ok;
}

bool vaultCryptoUnlock(const char *pin) {
  uint32_t startedMs = millis();
  vaultCryptoClear(vaultKey, sizeof(vaultKey));
  legacyKey = false;
  wrapperNeedsRewrap = false;
  if (wrappedKeyExists()) {
    vaultUnlocked = unwrapKeyWithPin(pin, vaultKey);
    if (vaultUnlocked && wrapperNeedsRewrap) {
      wrapperNeedsRewrap = !wrapKeyWithPin(pin, vaultKey);
      if (wrapperNeedsRewrap) {
        vaultCryptoClear(vaultKey, sizeof(vaultKey));
        vaultUnlocked = false;
      }
    }
    Serial.printf("[PROFILE] vault unlock total: %lu ms (wrapped key, ok=%d)\n",
                  (unsigned long)(millis() - startedMs), vaultUnlocked ? 1 : 0);
    return vaultUnlocked;
  }

  uint8_t salt[VAULT_SALT_SIZE] = {0};
  vaultUnlocked = loadLegacySalt(salt) &&
                  deriveKey(pin, salt, sizeof(salt), vaultKey, "legacy-key",
                            VAULT_LEGACY_KDF_ITERATIONS);
  vaultCryptoClear(salt, sizeof(salt));
  legacyKey = vaultUnlocked;
  Serial.printf("[PROFILE] vault unlock total: %lu ms (legacy key, ok=%d)\n",
                (unsigned long)(millis() - startedMs), vaultUnlocked ? 1 : 0);
  return vaultUnlocked;
}

bool vaultCryptoIsLegacyKey() {
  return vaultUnlocked && legacyKey;
}

bool vaultCryptoBeginRandomMigration() {
  if (!vaultUnlocked || !legacyKey) return false;
  esp_fill_random(pendingVaultKey, sizeof(pendingVaultKey));
  migrationPending = true;
  return true;
}

bool vaultCryptoCommitRandomMigration(const char *pin) {
  if (!migrationPending || !wrapKeyWithPin(pin, pendingVaultKey)) return false;
  memcpy(vaultKey, pendingVaultKey, sizeof(vaultKey));
  vaultCryptoClear(pendingVaultKey, sizeof(pendingVaultKey));
  migrationPending = false;
  legacyKey = false;
  wrapperNeedsRewrap = false;
  return true;
}

void vaultCryptoAbortRandomMigration() {
  vaultCryptoClear(pendingVaultKey, sizeof(pendingVaultKey));
  migrationPending = false;
}

bool vaultCryptoChangePin(const char *newPin) {
  return vaultUnlocked && !legacyKey && wrapKeyWithPin(newPin, vaultKey);
}

void vaultCryptoLock() {
  vaultCryptoClear(vaultKey, sizeof(vaultKey));
  vaultCryptoClear(pendingVaultKey, sizeof(pendingVaultKey));
  migrationPending = false;
  legacyKey = false;
  vaultUnlocked = false;
}

bool vaultCryptoIsUnlocked() {
  return vaultUnlocked;
}

static size_t buildAssociatedData(const VaultRecordEnvelope &envelope,
                                  uint8_t output[12]) {
  memcpy(output, &envelope.magic, sizeof(envelope.magic));
  output[4] = envelope.version;
  memcpy(output + 5, &envelope.id, sizeof(envelope.id));
  memcpy(output + 7, &envelope.plaintextLength, sizeof(envelope.plaintextLength));
  memset(output + 9, 0, 3);
  return 12;
}

static bool encryptWithKey(const uint8_t key[VAULT_KEY_SIZE],
                           const PassRecord &record,
                           VaultRecordEnvelope &envelope) {
  memset(&envelope, 0, sizeof(envelope));
  envelope.magic = VAULT_RECORD_MAGIC;
  envelope.version = VAULT_RECORD_VERSION;
  envelope.id = record.id;
  envelope.plaintextLength = RECORD_SIZE;
  esp_fill_random(envelope.nonce, sizeof(envelope.nonce));
  uint8_t aad[12];
  size_t aadLength = buildAssociatedData(envelope, aad);
  mbedtls_gcm_context gcm;
  mbedtls_gcm_init(&gcm);
  bool ok = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 256) == 0;
  if (ok) {
    ok = mbedtls_gcm_crypt_and_tag(
      &gcm, MBEDTLS_GCM_ENCRYPT, RECORD_SIZE, envelope.nonce,
      sizeof(envelope.nonce), aad, aadLength,
      reinterpret_cast<const uint8_t *>(&record), envelope.ciphertext,
      VAULT_TAG_SIZE, envelope.tag) == 0;
  }
  mbedtls_gcm_free(&gcm);
  vaultCryptoClear(aad, sizeof(aad));
  return ok;
}

bool vaultCryptoEncrypt(const PassRecord &record, VaultRecordEnvelope &envelope) {
  return vaultUnlocked && encryptWithKey(vaultKey, record, envelope);
}

bool vaultCryptoEncryptPending(const PassRecord &record, VaultRecordEnvelope &envelope) {
  return migrationPending && encryptWithKey(pendingVaultKey, record, envelope);
}

bool vaultCryptoDecrypt(const VaultRecordEnvelope &envelope, PassRecord &record) {
  if (!vaultUnlocked || envelope.magic != VAULT_RECORD_MAGIC ||
      envelope.version != VAULT_RECORD_VERSION ||
      envelope.plaintextLength != RECORD_SIZE) return false;
  uint8_t aad[12];
  size_t aadLength = buildAssociatedData(envelope, aad);
  PassRecord candidate;
  mbedtls_gcm_context gcm;
  mbedtls_gcm_init(&gcm);
  bool ok = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, vaultKey, 256) == 0;
  if (ok) {
    ok = mbedtls_gcm_auth_decrypt(
      &gcm, RECORD_SIZE, envelope.nonce, sizeof(envelope.nonce),
      aad, aadLength, envelope.tag, VAULT_TAG_SIZE,
      envelope.ciphertext, reinterpret_cast<uint8_t *>(&candidate)) == 0;
  }
  mbedtls_gcm_free(&gcm);
  vaultCryptoClear(aad, sizeof(aad));
  if (!ok || candidate.id != envelope.id) {
    vaultCryptoClear(&candidate, sizeof(candidate));
    return false;
  }
  record = candidate;
  vaultCryptoClear(&candidate, sizeof(candidate));
  return true;
}
