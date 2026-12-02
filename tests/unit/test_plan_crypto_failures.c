#include <stdbool.h>
#include <secp256k1.h>
#include <secp256k1_extrakeys.h>
#include <secp256k1_schnorrsig.h>
#include <sodium.h>

/* Compile the real primops into this test executable so backend failures can
 * be injected without adding mutable test hooks to the runtime API.  The
 * archive's rplan.o is not needed: these definitions satisfy its references.
 * Reuse the op83 suite to exercise successful calls through the same code.
 */
static bool test_sign_fails;
static bool test_bip340_sign_fails;
static bool test_ed25519_scalarmult_fails;

static int test_sign_detached(unsigned char* signature,
                              unsigned long long* signature_len,
                              const unsigned char* message,
                              unsigned long long message_len,
                              const unsigned char* key) {
  if (test_sign_fails)
    return -1;
  return crypto_sign_ed25519_detached(signature, signature_len, message,
                                      message_len, key);
}

static int test_ed25519_scalarmult_base_noclamp(unsigned char* q,
                                                const unsigned char* n) {
  if (test_ed25519_scalarmult_fails)
    return -1;
  return crypto_scalarmult_ed25519_base_noclamp(q, n);
}

static int
test_bip340_sign_custom(const secp256k1_context* ctx, unsigned char* sig64,
                        const unsigned char* msg, size_t msglen,
                        const secp256k1_keypair* keypair,
                        secp256k1_schnorrsig_extraparams* extraparams) {
  if (test_bip340_sign_fails)
    return 0;
  return secp256k1_schnorrsig_sign_custom(ctx, sig64, msg, msglen, keypair,
                                          extraparams);
}

#define crypto_sign_ed25519_detached test_sign_detached
#define crypto_scalarmult_ed25519_base_noclamp                                 \
  test_ed25519_scalarmult_base_noclamp
#define secp256k1_schnorrsig_sign_custom test_bip340_sign_custom
#include "../../pkg/plan/src/rplan.c"
#undef secp256k1_schnorrsig_sign_custom
#undef crypto_scalarmult_ed25519_base_noclamp
#undef crypto_sign_ed25519_detached

#include "test_plan_op83.c"

static secp256k1_context* saved_secp_ctx;

static void test_crypto_backend_restore(void) {
  rp_sodium_status = sodium_init();
  if (saved_secp_ctx != NULL) {
    rp_secp_ctx = saved_secp_ctx;
    saved_secp_ctx = NULL;
  }
  test_sign_fails = false;
  test_bip340_sign_fails = false;
  test_ed25519_scalarmult_fails = false;
}

TEST_FIXTURE(crypto_failures, NULL, test_crypto_backend_restore)

TEST(crypto_failures, initialization_failure_is_catchable) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;

  /* Complete pthread_once before simulating its cached failure result. */
  rp_crypto_init(t);
  rp_sodium_status = -1;
  pl_vpush(t, 0);
  pl_vpush(t, 0);
  test_crypto_rejection(t, "Sha256", 2, base,
                        "crypto: sodium initialization failed");
  t->vsp = base;
  test_rt_free(&rt);
}

TEST(crypto_failures, secp256k1_initialization_failure_is_catchable) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;

  /* Complete pthread_once before simulating its cached failure result. */
  (void)rp_secp_init(t);
  saved_secp_ctx = rp_secp_ctx;
  rp_secp_ctx = NULL;

  pl_vpush(
      t,
      test_crypto_bar(
          t,
          "0000000000000000000000000000000000000000000000000000000000000003"));
  test_crypto_rejection(t, "Bip340PublicKey", 1, base,
                        "crypto: secp256k1 initialization failed");
  test_crypto_rejection(t, "Bip340Keygen", 1, base,
                        "crypto: secp256k1 initialization failed");
  t->vsp = base;
  test_rt_free(&rt);
}

TEST(crypto_failures, signing_failure_is_catchable) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;
  uint8_t seed[33] = {0};
  seed[32] = 1;
  pl_vpush(t, pl_nat_from_bytes(t, seed, sizeof(seed)));
  pl_vpush(t, 1);

  test_sign_fails = true;
  test_crypto_rejection(t, "Ed25519Sign", 2, base,
                        "Ed25519Sign: signing failed");
  test_sign_fails = false;
  /* Catching the failure leaves this thread usable for another signature. */
  ASSERT_EQ(pl_nat_byte_len(test_crypto(t, "Ed25519Sign", 2, base)), 65);
  t->vsp = base;
  test_rt_free(&rt);
}

TEST(crypto_failures, bip340_signing_failure_is_catchable) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;
  pl_vpush(
      t,
      test_crypto_bar(
          t,
          "0000000000000000000000000000000000000000000000000000000000000003"));
  pl_vpush(t, 1);
  pl_vpush(
      t,
      test_crypto_bar(
          t,
          "0000000000000000000000000000000000000000000000000000000000000000"));

  test_bip340_sign_fails = true;
  test_crypto_rejection(t, "Bip340Sign", 3, base, "Bip340Sign: signing failed");
  test_bip340_sign_fails = false;
  /* Catching the failure leaves this thread usable for another signature. */
  ASSERT_EQ(pl_nat_byte_len(test_crypto(t, "Bip340Sign", 3, base)), 65);
  t->vsp = base;
  test_rt_free(&rt);
}

TEST(crypto_failures, ed25519_add_scalar_failure_is_catchable) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;
  pl_vpush(
      t,
      test_crypto_bar(
          t,
          "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a"));
  pl_vpush(
      t,
      test_crypto_bar(
          t,
          "0100000000000000000000000000000000000000000000000000000000000000"));

  test_ed25519_scalarmult_fails = true;
  test_crypto_rejection(t, "Ed25519AddScalarPub", 2, base,
                        "Ed25519AddScalarPub: scalar multiplication failed");
  test_ed25519_scalarmult_fails = false;
  ASSERT_EQ(pl_nat_byte_len(test_crypto(t, "Ed25519AddScalarPub", 2, base)),
            33);
  t->vsp = base;
  test_rt_free(&rt);
}
