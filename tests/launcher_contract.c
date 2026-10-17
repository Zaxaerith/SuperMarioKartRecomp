/*
 * Super Mario Kart Recomp - Launcher Contract & Verification Tests
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <assert.h>

#define SDL_MAIN_HANDLED
#include <SDL.h>

#include "crc32.h"
#include "sha256.h"
#include "keybinds.h"
#include "host_paths.h"
#include "launcher_cache.h"
#include "recomp_launcher.h"
#include "launcher_profile.h"

static const uint8_t kExpectedSha256[32] = {
    0x2a, 0xda, 0x89, 0x19, 0x68, 0x80, 0x87, 0xbe,
    0x60, 0xa6, 0xa4, 0x8c, 0xac, 0xe8, 0xf8, 0x77,
    0xad, 0xd6, 0x0c, 0x45, 0xd2, 0xe5, 0xd0, 0x9e,
    0x24, 0x42, 0xfa, 0xa5, 0x5b, 0xe6, 0x2a, 0x49,
};
#define EXPECTED_CRC32 0xCD80DB86u
#define EXPECTED_CRC32_ALT 0xC7880A64u
#define ROM_PAYLOAD_SIZE 524288u

/* Stubs for runner hooks referenced by runner objects */
void *g_spc_player = NULL;
void RtlApuLock(void) {}
void RtlApuUnlock(void) {}
void debug_on_block_enter(uint32_t pc, uint32_t a, uint32_t x, uint32_t y) {(void)pc;(void)a;(void)x;(void)y;}
void debug_on_wram_write_byte(uint32_t a, uint8_t b, uint8_t c) {(void)a;(void)b;(void)c;}
void debug_on_wram_write_word(uint32_t a, uint16_t b, uint16_t c) {(void)a;(void)b;(void)c;}
void Die(const char *s) {fprintf(stderr, "FATAL: %s\n", s); exit(1);}

static int s_tests_run = 0;
static int s_tests_passed = 0;

#define TEST_ASSERT(cond, msg) do { \
    s_tests_run++; \
    if (!(cond)) { \
        fprintf(stderr, "[-] FAIL: %s (line %d): %s\n", __func__, __LINE__, msg); \
        return 0; \
    } else { \
        s_tests_passed++; \
    } \
} while (0)

/* Helper: verify a ROM payload buffer */
static int verify_rom_payload(const uint8_t *data, size_t size) {
    if (!data || size != ROM_PAYLOAD_SIZE) {
        printf("[DEBUG] verify_rom_payload: size mismatch (got %zu, expected %u)\n", size, ROM_PAYLOAD_SIZE);
        return 0;
    }
    uint8_t actual_sha[32];
    sha256_compute(data, size, actual_sha);
    if (memcmp(actual_sha, kExpectedSha256, 32) != 0) {
        printf("[DEBUG] verify_rom_payload: SHA256 mismatch!\n  Got: ");
        for (int i=0; i<32; i++) printf("%02x", actual_sha[i]);
        printf("\n  Exp: ");
        for (int i=0; i<32; i++) printf("%02x", kExpectedSha256[i]);
        printf("\n");
        return 0;
    }
    uint32_t actual_crc = crc32_compute(data, size);
    if (actual_crc != EXPECTED_CRC32 && actual_crc != EXPECTED_CRC32_ALT) {
        printf("[DEBUG] verify_rom_payload: CRC32 mismatch! Got 0x%08X, Exp 0x%08X\n", actual_crc, EXPECTED_CRC32);
        return 0;
    }
    return 1;
}

/* Helper: load file with SMC header support */
static uint8_t* load_rom_file(const char *path, size_t *out_size) {
    if (!path || !path[0]) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    if (sz < (long)ROM_PAYLOAD_SIZE) {
        fclose(f);
        return NULL;
    }
    size_t header_skip = (sz % 1024 == 512) ? 512 : 0;
    size_t payload_len = (size_t)sz - header_skip;
    if (payload_len != ROM_PAYLOAD_SIZE) {
        fclose(f);
        return NULL;
    }
    uint8_t *buf = (uint8_t*)malloc(sz);
    if (!buf || fread(buf, 1, sz, f) != (size_t)sz) {
        if (buf) free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    uint8_t *payload = (uint8_t*)malloc(payload_len);
    memcpy(payload, buf + header_skip, payload_len);
    free(buf);
    *out_size = payload_len;
    return payload;
}

static int test_headerless_rom(void) {
    printf("[*] Running test_headerless_rom...\n");
    const char *candidates[] = {
        "Super Mario Kart (USA).sfc",
        "../Super Mario Kart (USA).sfc",
        "../../Super Mario Kart (USA).sfc"
    };
    uint8_t *rom = NULL;
    size_t sz = 0;
    for (size_t i = 0; i < sizeof(candidates)/sizeof(candidates[0]); i++) {
        rom = load_rom_file(candidates[i], &sz);
        if (rom) break;
    }
    TEST_ASSERT(rom != NULL, "Could not load Super Mario Kart (USA).sfc");
    TEST_ASSERT(sz == ROM_PAYLOAD_SIZE, "Payload size must be 524,288 bytes");
    TEST_ASSERT(verify_rom_payload(rom, sz) == 1, "Headerless ROM verification failed");
    free(rom);
    return 1;
}

static int test_headered_rom_synthetic(void) {
    printf("[*] Running test_headered_rom_synthetic...\n");
    /* Load valid ROM and prepend a 512-byte copier header */
    size_t sz = 0;
    uint8_t *valid_rom = load_rom_file("Super Mario Kart (USA).sfc", &sz);
    if (!valid_rom) valid_rom = load_rom_file("../Super Mario Kart (USA).sfc", &sz);
    TEST_ASSERT(valid_rom != NULL, "Need valid ROM to create synthetic headered file");

    const char *tmp_headered = "test_headered_temp.smc";
    FILE *f = fopen(tmp_headered, "wb");
    TEST_ASSERT(f != NULL, "Failed to create temp headered file");

    uint8_t header[512];
    memset(header, 0xAA, sizeof(header));
    fwrite(header, 1, 512, f);
    fwrite(valid_rom, 1, sz, f);
    fclose(f);
    free(valid_rom);

    /* Test loader on headered file */
    size_t loaded_sz = 0;
    uint8_t *loaded = load_rom_file(tmp_headered, &loaded_sz);
    remove(tmp_headered);

    TEST_ASSERT(loaded != NULL, "Loader failed on 512-byte headered file");
    TEST_ASSERT(loaded_sz == ROM_PAYLOAD_SIZE, "Stripped payload size must be 524,288");
    TEST_ASSERT(verify_rom_payload(loaded, loaded_sz) == 1, "Headered ROM payload verification failed");
    free(loaded);
    return 1;
}

static int test_invalid_rom_rejection(void) {
    printf("[*] Running test_invalid_rom_rejection...\n");
    uint8_t bad_data[ROM_PAYLOAD_SIZE];
    memset(bad_data, 0, sizeof(bad_data));
    TEST_ASSERT(verify_rom_payload(bad_data, sizeof(bad_data)) == 0, "All-zero ROM must be rejected");

    bad_data[0] = 0x78; /* SEI */
    TEST_ASSERT(verify_rom_payload(bad_data, sizeof(bad_data)) == 0, "Corrupted ROM must be rejected");

    TEST_ASSERT(verify_rom_payload(bad_data, 100) == 0, "Short ROM must be rejected");
    TEST_ASSERT(verify_rom_payload(NULL, 0) == 0, "NULL ROM must be rejected");
    return 1;
}

static int test_nonexistent_rom(void) {
    printf("[*] Running test_nonexistent_rom...\n");
    size_t sz = 0;
    uint8_t *rom = load_rom_file("non_existent_file_xyz_12345.sfc", &sz);
    TEST_ASSERT(rom == NULL, "Nonexistent ROM must return NULL");
    return 1;
}

static int test_input_packing(void) {
    printf("[*] Running test_input_packing...\n");
    /* Verify packing p1 | (p2 << 12) */
    uint32_t p1 = 0x0ABC; // 12-bit
    uint32_t p2 = 0x0DEF; // 12-bit
    uint32_t packed = p1 | (p2 << 12);
    TEST_ASSERT((packed & 0xFFF) == 0x0ABC, "P1 unpacked bits mismatch");
    TEST_ASSERT(((packed >> 12) & 0xFFF) == 0x0DEF, "P2 unpacked bits mismatch");
    return 1;
}

static int test_keybinds_independence(void) {
    printf("[*] Running test_keybinds_independence...\n");
    const char *tmp_ini = "test_keybinds_temp.ini";
    keybinds_init(tmp_ini);

    /* P1 button 0 (A) -> K, P2 button 0 (A) -> KP_3 */
    keybinds_set_button(1, 0, SDL_SCANCODE_K);
    keybinds_set_button(2, 0, SDL_SCANCODE_KP_3);

    SDL_Scancode p1_a = keybinds_get_button(1, 0);
    SDL_Scancode p2_a = keybinds_get_button(2, 0);

    TEST_ASSERT(p1_a == SDL_SCANCODE_K, "P1 button A mismatch");
    TEST_ASSERT(p2_a == SDL_SCANCODE_KP_3, "P2 button A mismatch");
    TEST_ASSERT(p1_a != p2_a, "P1 and P2 button A must not alias each other");

    keybinds_save();
    remove(tmp_ini);
    return 1;
}

static int test_launcher_game_info_profile(void) {
    printf("[*] Running test_launcher_game_info_profile...\n");
    RecompLauncherCGameInfo gi;
    memset(&gi, 0, sizeof(gi));
    int res = launcher_profile_apply("snes", &gi);
    TEST_ASSERT(res == 1, "launcher_profile_apply('snes') must return 1");
    TEST_ASSERT(strcmp(gi.platform, "SUPER NINTENDO") == 0, "Platform must be SUPER NINTENDO");
    TEST_ASSERT(strcmp(gi.rom_noun, "ROM") == 0, "ROM noun must be ROM");
    return 1;
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("=========================================\n");
    printf(" Super Mario Kart Launcher Contract Tests\n");
    printf("=========================================\n");

    int ok = 1;
    ok &= test_headerless_rom();
    ok &= test_headered_rom_synthetic();
    ok &= test_invalid_rom_rejection();
    ok &= test_nonexistent_rom();
    ok &= test_input_packing();
    ok &= test_keybinds_independence();
    ok &= test_launcher_game_info_profile();

    printf("=========================================\n");
    printf(" Tests Run: %d, Passed: %d\n", s_tests_run, s_tests_passed);
    if (ok && s_tests_run == s_tests_passed) {
        printf(" ALL TESTS PASSED!\n");
        printf("=========================================\n");
        return 0;
    } else {
        printf(" SOME TESTS FAILED!\n");
        printf("=========================================\n");
        return 1;
    }
}
