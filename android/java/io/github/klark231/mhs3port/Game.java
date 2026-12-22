package io.github.klark231.mhs3port;

// What identifies this game in the user's files: the rest of the start screen is the same in every port.
final class Game {
    static final String NAME = "Monster Hunter Stories 3";
    // The Switch 2 release (a 04… program ID)
    static final long APP_ID = 0x0400D1E0237CC000L;
    // Versions are recognised by the build ID of the ExeFS main (bytes 0x40-0x53 of the NSO header). KNOWN_BUILDS:
    // {build ID, version, size of VERSION_FILE in that version's RomFS or null}. STRICT_VERSION: only those builds
    // (ports with address-specific patches); otherwise any build of the game is accepted with a notice.
    // The ExeFS this port was started from: build A95373DF (RE Engine, SDK 19+; its version is not known yet).
    static final String VERSION = "unknown";
    static final String BUILD_ID = "a95373dfb518a0879dbbfd34c89df87a481706a4";
    static final String[][] KNOWN_BUILDS = {{"a95373dfb518a0879dbbfd34c89df87a481706a4", "unknown", null}};
    static final boolean STRICT_VERSION = false;
    static final String VERSION_FILE = null;  // relative to the RomFS root (null: not checked)
    // RE Engine games keep their data in re_chunk_000.pak (and patch paks) at the RomFS root, as MH Rise does.
    static final String ROMFS_MARKER = "re_chunk_000.pak";
    static final String UPDATE_MARKER = null;  // only present with the update applied (null: not checked)
    static final String DLC_MARKER = null;     // not known yet
    // Files the ExeFS folder must contain besides main and main.npdm (the game's own libraries, loaded as they are):
    // subsdk0 and subsdk1 (one of them carries NVIDIA's DLSS shaders, dlss.nss).
    static final String[] EXEFS_EXTRA = {"subsdk0", "subsdk1"};
    // Unreal Engine settings in the menu (ue_cvars.cpp, Persona 3 Reload only): off, this is an RE Engine game.
    static final boolean UNREAL = false;

    private Game() {}
}
