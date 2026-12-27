/* pack_model.c — F1 packer for the iCE40 port's model image.
 *
 * Consumes the pinned oracle model by inclusion (the compiler is the parser)
 * and emits, into the directory named by argv[1]:
 *
 *   model_image.bin      the 27,312-byte device image defined in IMAGE.md
 *   canonical.bin        the 54,816-byte fingerprint-domain byte stream
 *   canonical_betas.bin  the 13 beta scalars, 8-byte little-endian each
 *
 * The packer refuses to emit anything unless the FNV-1a-64 fingerprint of the
 * canonical stream equals the pinned 85a1925897161e9b, computed two ways: over
 * the raw in-memory tensor bytes exactly as src/bitgpt_verify.c does, and over
 * the explicitly little-endian canonical stream it writes. On a big-endian
 * host the two disagree and the packer stops; the image format is defined in
 * IMAGE.md, not by whatever this host's memory happens to hold.
 *
 * Everything here is development tooling: it writes only below the directory
 * it is given, which the Makefile places under build/development/fpga/.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fp_math.h"
#include "model_int.h"

/* ---- published image constants (IMAGE.md is the normative copy) ---------- */

#define IMG_MAGIC        "IBGPTIMG"
#define IMG_VERSION      1
#define IMG_HEADER_BYTES 448
#define IMG_IMAGE_BYTES  27312
#define IMG_SECTIONS     19
#define IMG_MODEL_ID     "int-bitgpt-alu-d32-relu-s1337-v1"
#define ENC_TERNARY      0x01
#define ENC_Q16_48_LE    0x02

#define EXPECTED_FINGERPRINT 0x85a1925897161e9bULL

/* SHA-256 of models/alu_d32_relu_s1337.h, from models/manifest.json.
 * check_image.py re-derives this from the file and the manifest; the packer
 * only transcribes it into the header. */
static const uint8_t ARTIFACT_SHA256[32] = {
    0x76, 0x88, 0xe3, 0x02, 0x5c, 0x5d, 0xe2, 0xba, 0xfe, 0x91, 0x73, 0xca,
    0xbb, 0xb4, 0x52, 0x56, 0xd5, 0xf7, 0x1e, 0x75, 0xc5, 0xaa, 0x6d, 0x7b,
    0x70, 0x27, 0x47, 0xf2, 0x52, 0x55, 0xf8, 0xda,
};

/* ---- tensor table: copied from src/bitgpt_verify.c:143-149 ---------------
 * Order is normative: it is the fingerprint's byte order and the image's
 * section order. Do not reorder. */
typedef struct { const char *name; int per_layer; int is_i8; long n; } tinfo_t;
static const tinfo_t TENSORS[] = {
    {"qkv_w", 1, 1, 3L * M_D * M_D}, {"proj_w", 1, 1, (long)M_D * M_D}, {"fc1_w", 1, 1, 4L * M_D * M_D},
    {"fc2_w", 1, 1, 4L * M_D * M_D}, {"head_w", 0, 1, (long)M_VOCAB * M_D}, {"tok_emb", 0, 0, (long)M_VOCAB * M_D},
    {"sig_emb", 0, 0, (long)M_NSIG * M_D}, {"seg_emb", 0, 0, 5L * M_D}, {"lnf_w", 0, 0, M_D}, {"lnf_b", 0, 0, M_D},
    {"ln1_w", 1, 0, M_D}, {"ln1_b", 1, 0, M_D}, {"ln2_w", 1, 0, M_D}, {"ln2_b", 1, 0, M_D},
    {"qkv_b", 1, 0, 3L * M_D}, {"proj_b", 1, 0, M_D}, {"fc1_b", 1, 0, 4L * M_D}, {"fc2_b", 1, 0, M_D},
};
#define NTENSORS ((int)(sizeof(TENSORS) / sizeof(*TENSORS)))

static const void *tensor_ptr(int t, long layer) {
    switch (t) {
    case 0: return QKV_W[layer];  case 1: return PROJ_W[layer];
    case 2: return FC1_W[layer];  case 3: return FC2_W[layer];
    case 4: return head_w;        case 5: return tok_emb;
    case 6: return sig_emb;       case 7: return seg_emb;
    case 8: return lnf_w;         case 9: return lnf_b;
    case 10: return LN1_W[layer]; case 11: return LN1_B[layer];
    case 12: return LN2_W[layer]; case 13: return LN2_B[layer];
    case 14: return QKV_B[layer]; case 15: return PROJ_B[layer];
    case 16: return FC1_B[layer]; case 17: return FC2_B[layer];
    default: fprintf(stderr, "internal: bad tensor id %d\n", t); exit(2);
    }
}

/* Beta order: the ternary tensors' order, layer-inner, head last. Outside the
 * fingerprint domain (bitgpt_verify.c:179-183), inside the image. */
#define NBETAS 13
static void beta_values(fixed_t out[NBETAS]) {
    int k = 0;
    for (int l = 0; l < M_L; l++) out[k++] = QKV_W_BETA[l];
    for (int l = 0; l < M_L; l++) out[k++] = PROJ_W_BETA[l];
    for (int l = 0; l < M_L; l++) out[k++] = FC1_W_BETA[l];
    for (int l = 0; l < M_L; l++) out[k++] = FC2_W_BETA[l];
    out[k++] = head_w_beta;
    if (k != NBETAS) { fprintf(stderr, "internal: beta count %d\n", k); exit(2); }
}

/* ---- FNV-1a-64, constants copied from src/bitgpt_verify.c:185,190 -------- */
static uint64_t fnv1a64(const uint8_t *p, long n, uint64_t h) {
    for (long i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}
#define FNV_BASIS 1469598103934665603ULL

/* ---- SHA-256 (FIPS 180-4), self-contained -------------------------------- */
static const uint32_t SHA_K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};
static uint32_t rotr32(uint32_t x, int r) { return (x >> r) | (x << (32 - r)); }
static void sha256_block(uint32_t h[8], const uint8_t *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[4 * i] << 24) | ((uint32_t)p[4 * i + 1] << 16) |
               ((uint32_t)p[4 * i + 2] << 8) | (uint32_t)p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = hh + S1 + ch + SHA_K[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + mj;
        hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}
static void sha256(const uint8_t *msg, long len, uint8_t out[32]) {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                     0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    long i = 0;
    for (; i + 64 <= len; i += 64) sha256_block(h, msg + i);
    uint8_t tail[128];
    long rem = len - i;
    memcpy(tail, msg + i, (size_t)rem);
    tail[rem] = 0x80;
    long pad = (rem + 1 + 8 <= 64) ? 64 : 128;
    memset(tail + rem + 1, 0, (size_t)(pad - rem - 1 - 8));
    uint64_t bits = (uint64_t)len * 8;
    for (int b = 0; b < 8; b++) tail[pad - 1 - b] = (uint8_t)(bits >> (8 * b));
    sha256_block(h, tail);
    if (pad == 128) sha256_block(h, tail + 64);
    for (int k = 0; k < 8; k++) {
        out[4 * k + 0] = (uint8_t)(h[k] >> 24); out[4 * k + 1] = (uint8_t)(h[k] >> 16);
        out[4 * k + 2] = (uint8_t)(h[k] >> 8);  out[4 * k + 3] = (uint8_t)(h[k]);
    }
}

/* ---- byte helpers -------------------------------------------------------- */
static void put_u16be(uint8_t *p, unsigned v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put_u32be(uint8_t *p, unsigned long v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static void put_u64be(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * (7 - i)));
}
static void put_q_le(uint8_t *p, fixed_t v) {
    uint64_t u = (uint64_t)v;
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(u >> (8 * i));
}
static void hex32(const uint8_t d[32], char out[65]) {
    for (int i = 0; i < 32; i++) sprintf(out + 2 * i, "%02x", d[i]);
}
_Noreturn static void die(const char *msg) { fprintf(stderr, "PACK=FAIL %s\n", msg); exit(1); }

static void write_file(const char *dir, const char *name, const uint8_t *p, long n) {
    char path[4096];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "PACK=FAIL cannot open %s\n", path); exit(1); }
    if (fwrite(p, 1, (size_t)n, f) != (size_t)n || fclose(f) != 0) {
        fprintf(stderr, "PACK=FAIL short write %s\n", path); exit(1);
    }
}

int main(int argc, char **argv) {
    if (argc != 2) { fprintf(stderr, "usage: pack_model <output-dir>\n"); return 2; }
    const char *dir = argv[1];

    /* geometry is taken from the included model, then checked against the
     * published constants so a silently different model cannot pack */
    if (M_D != 32 || M_L != 3 || M_H != 2 || M_W != 6 || M_VOCAB != 17 ||
        M_NSIG != 5 || M_SIG_MOD != 4 || M_NOPS != 5)
        die("model geometry differs from the published image constants");
    if ((int)(sizeof(M_OP_IDS) / sizeof(*M_OP_IDS)) != M_NOPS)
        die("M_OP_IDS length differs from M_NOPS");
    if (strlen(IMG_MODEL_ID) != 32) die("model_id is not exactly 32 bytes");

    /* ---- canonical stream (fingerprint domain) + section payloads -------- */
    static uint8_t canonical[64 * 1024];
    static uint8_t payload[32 * 1024];
    static uint8_t image[IMG_IMAGE_BYTES];
    long cn = 0, pn = 0;
    long sec_off[IMG_SECTIONS], sec_len[IMG_SECTIONS], sec_cnt[IMG_SECTIONS];
    int sec_enc[IMG_SECTIONS], sec_layers[IMG_SECTIONS];

    for (int t = 0; t < NTENSORS; t++) {
        int layers = TENSORS[t].per_layer ? M_L : 1;
        long n = TENSORS[t].n;
        sec_off[t] = IMG_HEADER_BYTES + pn;
        sec_cnt[t] = n * layers;
        sec_layers[t] = layers;
        if (TENSORS[t].is_i8) {
            sec_enc[t] = ENC_TERNARY;
            if (n % 4) die("ternary tensor length not a multiple of 4");
            for (int l = 0; l < layers; l++) {
                const int8_t *p = tensor_ptr(t, l);
                long base = pn;
                memset(payload + base, 0, (size_t)(n / 4));
                for (long i = 0; i < n; i++) {
                    int8_t v = p[i];
                    unsigned code;
                    if (v == 0) code = 0; else if (v == 1) code = 1; else if (v == -1) code = 2;
                    else die("ternary weight outside {-1,0,+1}");
                    payload[base + i / 4] |= (uint8_t)(code << (2 * (i % 4)));
                }
                pn += n / 4;
                /* canonical: the raw int8 bytes, exactly the fingerprint's view */
                memcpy(canonical + cn, p, (size_t)n);
                cn += n;
            }
        } else {
            sec_enc[t] = ENC_Q16_48_LE;
            for (int l = 0; l < layers; l++) {
                const fixed_t *p = tensor_ptr(t, l);
                for (long i = 0; i < n; i++) {
                    put_q_le(payload + pn, p[i]); pn += 8;
                    put_q_le(canonical + cn, p[i]); cn += 8;
                }
            }
        }
        sec_len[t] = (IMG_HEADER_BYTES + pn) - sec_off[t];
    }

    /* section 19: the 13 betas, Q16.48 little-endian */
    static uint8_t beta_bytes[NBETAS * 8];
    {
        fixed_t betas[NBETAS];
        beta_values(betas);
        int s = IMG_SECTIONS - 1;
        sec_off[s] = IMG_HEADER_BYTES + pn;
        sec_cnt[s] = NBETAS;
        sec_enc[s] = ENC_Q16_48_LE;
        sec_layers[s] = 1;
        for (int i = 0; i < NBETAS; i++) {
            put_q_le(payload + pn, betas[i]); pn += 8;
            put_q_le(beta_bytes + 8 * i, betas[i]);
        }
        sec_len[s] = (IMG_HEADER_BYTES + pn) - sec_off[s];
    }

    if (cn != 54816) die("canonical stream is not 54,816 bytes");
    if (IMG_HEADER_BYTES + pn != IMG_IMAGE_BYTES) die("payload does not close the 27,312-byte image");
    for (int s = 0; s < IMG_SECTIONS; s++)
        if (sec_off[s] % 8) die("section offset not 8-aligned");

    /* ---- fingerprint, both ways ------------------------------------------ */
    uint64_t fp_raw = FNV_BASIS;
    for (int t = 0; t < NTENSORS; t++)
        for (int l = 0; l < (TENSORS[t].per_layer ? M_L : 1); l++)
            fp_raw = fnv1a64(tensor_ptr(t, l), TENSORS[t].n * (TENSORS[t].is_i8 ? 1 : (long)sizeof(fixed_t)), fp_raw);
    uint64_t fp_canon = fnv1a64(canonical, cn, FNV_BASIS);
    if (fp_raw != fp_canon)
        die("raw-memory and canonical-stream fingerprints disagree (big-endian host?)");
    if (fp_raw != EXPECTED_FINGERPRINT)
        die("model fingerprint does not match the pinned 85a1925897161e9b");

    /* ---- header ---------------------------------------------------------- */
    memset(image, 0, sizeof(image));
    memcpy(image, IMG_MAGIC, 8);
    put_u16be(image + 8, IMG_VERSION);
    put_u16be(image + 10, IMG_HEADER_BYTES);
    put_u32be(image + 12, IMG_IMAGE_BYTES);
    memcpy(image + 16, IMG_MODEL_ID, 32);
    {
        unsigned geom[8] = {M_D, M_L, M_H, M_W, M_VOCAB, M_NSIG, M_SIG_MOD, M_NOPS};
        for (int i = 0; i < 8; i++) put_u16be(image + 48 + 2 * i, geom[i]);
    }
    memcpy(image + 64, ARTIFACT_SHA256, 32);
    put_u64be(image + 96, fp_raw);
    uint8_t payload_sha[32];
    sha256(payload, pn, payload_sha);
    memcpy(image + 104, payload_sha, 32);
    put_u16be(image + 136, IMG_SECTIONS);
    /* bytes 138..143 reserved, already zero */
    for (int s = 0; s < IMG_SECTIONS; s++) {
        uint8_t *e = image + 144 + 16 * s;
        put_u32be(e + 0, (unsigned long)sec_off[s]);
        put_u32be(e + 4, (unsigned long)sec_len[s]);
        put_u32be(e + 8, (unsigned long)sec_cnt[s]);
        e[12] = (uint8_t)sec_enc[s];
        e[13] = (uint8_t)sec_layers[s];
        /* e[14..15] reserved, zero */
    }
    memcpy(image + IMG_HEADER_BYTES, payload, (size_t)pn);

    /* ---- emit -------------------------------------------------------------
     * Every write is here, after every validation and construction check
     * above.  A validation failure therefore emits nothing.  An I/O failure
     * can leave a prefix of this three-file set; callers must reject the
     * nonzero exit and use a fresh output directory for the next attempt. */
    write_file(dir, "model_image.bin", image, IMG_IMAGE_BYTES);
    write_file(dir, "canonical.bin", canonical, cn);
    write_file(dir, "canonical_betas.bin", beta_bytes, NBETAS * 8);

    uint8_t image_sha[32];
    sha256(image, IMG_IMAGE_BYTES, image_sha);
    char ih[65], ph[65];
    hex32(image_sha, ih); hex32(payload_sha, ph);
    printf("image bytes: %d\n", IMG_IMAGE_BYTES);
    printf("image sha256: %s\n", ih);
    printf("payload sha256: %s\n", ph);
    printf("model fingerprint: %016llx\n", (unsigned long long)fp_raw);
    printf("canonical bytes: %ld\n", cn);
    printf("PACK=PASS image=%dB sha256=%s\n", IMG_IMAGE_BYTES, ih);
    return 0;
}
