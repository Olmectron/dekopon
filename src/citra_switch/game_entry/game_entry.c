// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// A game's own entry in the Homebrew Menu (or behind a forwarder): it starts toronja.nro with the
// game's ROM as its argument and ends, so the game opens like a 3ds-nx port: its title and icon
// in the menu, Toronja's launch screen, the game, and back to the menu afterwards.
//
// tools/hybrid/make_game_entry.py makes one per game from this NRO: it writes the two paths into
// g_entry below (found by its magic) and the game's title and icon into the NRO's assets. No
// rebuild, and nothing of the game is in the file but its path.

#include <stdio.h>
#include <string.h>
#include <switch.h>

#define ENTRY_MAGIC "TORONJA-GAME-ENTRY-V1"

struct GameEntry {
    char magic[32];
    char nro[256]; // The emulator's NRO.
    char rom[768]; // The game, as Toronja opens it.
};

// volatile and used: the compiler must keep it whole and read it at run time, as the tool
// rewrites it in the file.
__attribute__((used)) static volatile struct GameEntry g_entry = {
    ENTRY_MAGIC,
    "sdmc:/switch/toronja.nro",
    "",
};

static void copy_field(char* out, size_t size, const volatile char* in) {
    size_t i = 0;
    for (; i + 1 < size && in[i]; ++i) {
        out[i] = in[i];
    }
    out[i] = '\0';
}

static void fail(const char* what, const char* detail) {
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    printf("Toronja game entry\n\n%s\n%s\n\nPress + to leave.\n", what, detail);
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) {
            break;
        }
        consoleUpdate(NULL);
    }
    consoleExit(NULL);
}

int main(int argc, char* argv[]) {
    (void)argc;
    (void)argv;
    char nro[sizeof g_entry.nro];
    char rom[sizeof g_entry.rom];
    copy_field(nro, sizeof nro, g_entry.nro);
    copy_field(rom, sizeof rom, g_entry.rom);
    if (rom[0] == '\0') {
        fail("This entry names no game.", "Make one with tools/hybrid/make_game_entry.py.");
        return 0;
    }
    FILE* f = fopen(nro, "rb");
    if (f == NULL) {
        fail("Toronja is not where this entry expects it:", nro);
        return 0;
    }
    fclose(f);
    if (!envHasNextLoad()) {
        fail("This loader can't start another program.", "Start the entry from the Homebrew Menu.");
        return 0;
    }
    // argv[0] the program, argv[1] the ROM: what toronja.nro's main reads.
    static char args[sizeof nro + sizeof rom + 8];
    snprintf(args, sizeof args, "\"%s\" \"%s\"", nro, rom);
    const Result rc = envSetNextLoad(nro, args);
    if (R_FAILED(rc)) {
        char code[32];
        snprintf(code, sizeof code, "error 0x%x", rc);
        fail("Couldn't ask the loader to start Toronja:", code);
    }
    return 0;
}
