#ifndef PS3_DVD_H
#define PS3_DVD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Disc for the SDK's DVD functions: a .iso/.gcm/.ciso image, or an extracted disc folder that holds
// sys/boot.bin, sys/fst.bin and files/.
bool ps3_dvd_mount(const char* path);

// Searches PS3_APP_DIR/games and /dev_usbNNN/games, subfolders too. PS3_APP_DIR/disc.txt can name the disc
// by game ID or path; without it the first GALE01 revision 2 disc is used.
bool ps3_dvd_mount_default(void);

// Runs the callbacks of finished reads. The OS layer calls it where the GameCube took the DVD interrupt,
// with interrupts disabled. A callback in a read call breaks devcom, which marks itself busy after it.
void ps3_dvd_dispatch(void);

// Called after each finished read, so the OS layer can wake the thread that dispatches.
void ps3_dvd_set_notify(void (*notify)(void));

// Applies a mod's <archive>.patch file and the active mods' csp.png/stc.png textures to a file
// image in memory. Returns true when a patch or a texture was applied.
bool ps3_dvd_apply_patch(const char* filename, void* data, size_t size);

// Mod on/off states. The state for each folder name is kept in PS3_APP_DIR/mods.txt.
// A new folder starts off. Refresh finds new and removed mod folders and reloads the file overrides.
uint32_t ps3_dvd_mods_count(void);
bool ps3_dvd_mods_get(uint32_t index, char* name, size_t size, bool* enabled);
void ps3_dvd_mods_set(uint32_t index, bool enabled);
void ps3_dvd_mods_refresh(void);

// Xdelta patches. The patches are files in PS3_APP_DIR/xdelta or /dev_usbNNN/xdelta.
// The state for each patch file name is kept in PS3_APP_DIR/xdelta.txt and saved at once.
// Only one patch can be on. Enabling one turns the others off. A new patch starts off.
// The PS3 menu closes the game after a change so the patch applies on the next start.
uint32_t ps3_dvd_xdelta_count(void);
bool ps3_dvd_xdelta_get(uint32_t index, char* name, size_t size, bool* enabled);
void ps3_dvd_xdelta_set(uint32_t index, bool enabled);
// Called after the game starts its first frame. Empties and removes the boot marker; a boot
// that crashed before this point turns all xdelta patches off on the next start.
void ps3_dvd_xdelta_boot_confirm(void);

#endif
