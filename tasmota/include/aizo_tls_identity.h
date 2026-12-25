/* SPDX-License-Identifier: GPL-3.0-or-later
 * Owned BearSSL credentials shared by app provisioning and normal MQTT.
 */
#ifndef AIZO_TLS_IDENTITY_H
#define AIZO_TLS_IDENTITY_H
#include <base64.hpp>

class AizoTlsIdentity {
 public:
  br_x509_certificate certificate = {nullptr, 0};
  br_skey_decoder_context *key = nullptr;

  AizoTlsIdentity() = default;
  AizoTlsIdentity(const AizoTlsIdentity&) = delete;
  AizoTlsIdentity& operator=(const AizoTlsIdentity&) = delete;
  ~AizoTlsIdentity() { clear(); }

  void clear() {
    free(certificate.data);
    certificate = {nullptr, 0};
    if (key) { memset(key, 0, sizeof(*key)); free(key); key = nullptr; }
  }

  static bool decode(const char *pem, const char *label, uint8_t **der, size_t *length) {
    String source(pem);
    String begin = String("-----BEGIN ") + label + "-----";
    String end = String("-----END ") + label + "-----";
    int first = source.indexOf(begin), last = source.indexOf(end);
    if (first < 0 || last <= first) { return false; }
    first += begin.length();
    String encoded;
    if (!encoded.reserve(last - first)) { return false; }
    bool padding = false;
    for (int i = first; i < last; ++i) {
      char c = source[i];
      if (c == ' ' || c == '\r' || c == '\n' || c == '\t') { continue; }
      if (c == '=') { padding = true; }
      else if (padding || !((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                           (c >= '0' && c <= '9') || c == '+' || c == '/')) { return false; }
      encoded += c;
    }
    if (!encoded.length() || encoded.length() % 4 ||
        (padding && encoded.length() - encoded.indexOf('=') > 2)) { return false; }
    size_t size = decode_base64_length((unsigned char*)encoded.c_str());
    if (!size || size > 8192) { return false; }
    uint8_t *buffer = (uint8_t*)malloc(size);
    if (!buffer) { return false; }
    if (decode_base64((unsigned char*)encoded.c_str(), buffer) != size || buffer[0] != 0x30) {
      free(buffer);
      return false;
    }
    *der = buffer;
    *length = size;
    return true;
  }

  bool load(const char *certPem, const char *keyPem, bool validateKeyPair = true) {
    clear();
    const char *label = strstr(keyPem, "BEGIN RSA PRIVATE KEY") ? "RSA PRIVATE KEY" :
                        strstr(keyPem, "BEGIN EC PRIVATE KEY") ? "EC PRIVATE KEY" : "PRIVATE KEY";
    uint8_t *der = nullptr;
    size_t length = 0;
    if (!decode(keyPem, label, &der, &length)) { return false; }
    key = (br_skey_decoder_context*)malloc(sizeof(*key));
    if (key) {
      br_skey_decoder_init(key);
      br_skey_decoder_push(key, der, length);
    }
    memset(der, 0, length);
    free(der);
    if (!key || br_skey_decoder_last_error(key) ||
        !decode(certPem, "CERTIFICATE", &certificate.data, &certificate.data_len)) {
      clear(); return false;
    }
    // The TLS identity still needs valid, decodable PEM and DER objects, but
    // callers may defer certificate/key matching to the TLS handshake.
    if (!validateKeyPair) { return true; }
    // Decode on the heap: the Arduino loop also needs stack for TLS and BLE.
    br_x509_decoder_context *decoder = (br_x509_decoder_context*)malloc(sizeof(*decoder));
    if (!decoder) { clear(); return false; }
    br_x509_decoder_init(decoder, nullptr, nullptr, nullptr, nullptr);
    br_x509_decoder_push(decoder, certificate.data, certificate.data_len);
    const br_x509_pkey *publicKey = br_x509_decoder_get_pkey(decoder);
    bool matched = false;
    if (publicKey && publicKey->key_type == BR_KEYTYPE_RSA) {
      const br_rsa_private_key *rsa = br_skey_decoder_get_rsa(key);
      uint8_t modulus[256];
      if (rsa && rsa->n_bitlen <= 2048 && publicKey->key.rsa.nlen <= sizeof(modulus)) {
        size_t count = br_rsa_compute_modulus_get_default()(modulus, rsa);
        uint32_t exponent = br_rsa_compute_pubexp_get_default()(rsa), expected = 0;
        if (publicKey->key.rsa.elen <= 4) {
          for (size_t i = 0; i < publicKey->key.rsa.elen; ++i) { expected = (expected << 8) | publicKey->key.rsa.e[i]; }
          matched = count == publicKey->key.rsa.nlen && exponent && exponent == expected &&
                    memcmp(modulus, publicKey->key.rsa.n, count) == 0;
        }
      }
    } else if (publicKey && publicKey->key_type == BR_KEYTYPE_EC) {
      const br_ec_private_key *ec = br_skey_decoder_get_ec(key);
      uint8_t point[65];
      if (ec && ec->curve == BR_EC_secp256r1 && publicKey->key.ec.curve == ec->curve) {
        const br_ec_impl *impl = br_ec_get_default();
        size_t count = impl->mulgen(point, ec->x, ec->xlen, ec->curve);
        matched = count == publicKey->key.ec.qlen && memcmp(point, publicKey->key.ec.q, count) == 0;
      }
    }
    free(decoder);
    if (!matched) { clear(); }
    return matched;
  }

  void configure(BearSSL::WiFiClientSecure_light *client) {
    if (const br_rsa_private_key *rsa = br_skey_decoder_get_rsa(key)) {
      client->setClientRSACert(&certificate, rsa);
    } else {
      client->setClientECCert(&certificate, br_skey_decoder_get_ec(key), 0xFFFF, 0);
    }
  }
};
#endif
