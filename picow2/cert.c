/* self-signed ECDSA P-256 certificate + key made on the board (hardware RNG), kept in the flash sector before the settings */
#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/flash.h"
#include "hardware/flash.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/pk.h"
#include "mbedtls/ecp.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/bignum.h"
#include "lwip/altcp_tls.h"
#include "robopico.h"

#define CERT_OFFSET (PICO_FLASH_SIZE_BYTES - 2 * FLASH_SECTOR_SIZE)
#define CMAGIC 0x43455254u
typedef struct { uint32_t magic, clen, klen; uint8_t data[FLASH_SECTOR_SIZE - 12]; } certstore_t;
static certstore_t store;   /* RAM copy used for writing */

static void do_write(void *p) {
    flash_range_erase(CERT_OFFSET, FLASH_SECTOR_SIZE);
    flash_range_program(CERT_OFFSET, (const uint8_t *)&store, FLASH_SECTOR_SIZE);
}

static bool generate(void) {
    mbedtls_entropy_context ent; mbedtls_ctr_drbg_context drbg; mbedtls_pk_context pk; mbedtls_x509write_cert crt; mbedtls_mpi serial;
    mbedtls_entropy_init(&ent); mbedtls_ctr_drbg_init(&drbg); mbedtls_pk_init(&pk); mbedtls_x509write_crt_init(&crt); mbedtls_mpi_init(&serial);
    static unsigned char cbuf[700], kbuf[220];
    bool ok = false;
    char subj[80]; snprintf(subj, sizeof subj, "CN=%s,O=RoboPico", cfg.name);
    int cl = 0, kl = 0;
    log_line("tls: making a certificate (takes a moment)");
    if (mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &ent, (const unsigned char *)"robopico", 8)) goto out;
    if (mbedtls_pk_setup(&pk, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY))) goto out;
    if (mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(pk), mbedtls_ctr_drbg_random, &drbg)) goto out;
    unsigned char sn[8]; mbedtls_ctr_drbg_random(&drbg, sn, sizeof sn); sn[0] &= 0x7F;
    if (mbedtls_mpi_read_binary(&serial, sn, sizeof sn)) goto out;
    mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
    if (mbedtls_x509write_crt_set_serial(&crt, &serial)) goto out;
    if (mbedtls_x509write_crt_set_subject_name(&crt, subj)) goto out;
    if (mbedtls_x509write_crt_set_issuer_name(&crt, subj)) goto out;
    if (mbedtls_x509write_crt_set_validity(&crt, "20240101000000", "20491231235959")) goto out;
    mbedtls_x509write_crt_set_subject_key(&crt, &pk);
    mbedtls_x509write_crt_set_issuer_key(&crt, &pk);
    if (mbedtls_x509write_crt_set_basic_constraints(&crt, 0, -1)) goto out;
    cl = mbedtls_x509write_crt_der(&crt, cbuf, sizeof cbuf, mbedtls_ctr_drbg_random, &drbg);
    kl = mbedtls_pk_write_key_der(&pk, kbuf, sizeof kbuf);
    if (cl <= 0 || kl <= 0) goto out;
    memset(&store, 0xFF, sizeof store);
    store.magic = CMAGIC; store.clen = (uint32_t)cl; store.klen = (uint32_t)kl;
    memcpy(store.data, cbuf + sizeof cbuf - cl, (size_t)cl);          /* mbedtls writes DER at the END of the buffer */
    memcpy(store.data + cl, kbuf + sizeof kbuf - kl, (size_t)kl);
    ok = flash_safe_execute(do_write, NULL, 1000) == PICO_OK;
out:
    mbedtls_mpi_free(&serial); mbedtls_x509write_crt_free(&crt); mbedtls_pk_free(&pk); mbedtls_ctr_drbg_free(&drbg); mbedtls_entropy_free(&ent);
    return ok;
}

/* TLS server configuration (makes the certificate on first use or when `renew`) - NULL if it fails */
struct altcp_tls_config *cert_server_config(bool renew) {
    const certstore_t *f = (const certstore_t *)(XIP_BASE + CERT_OFFSET);
    if (renew || f->magic != CMAGIC || f->clen == 0 || f->clen > 700 || f->klen == 0 || f->klen > 220) {
        if (!generate()) { log_line("tls: certificate generation failed"); return NULL; }
        f = (const certstore_t *)(XIP_BASE + CERT_OFFSET);
    }
    struct altcp_tls_config *c = altcp_tls_create_config_server_privkey_cert(f->data + f->clen, f->klen, NULL, 0, f->data, f->clen);
    if (!c) log_line("tls: certificate / key rejected");
    return c;
}
