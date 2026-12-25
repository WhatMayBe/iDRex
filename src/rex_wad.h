#ifndef REX_WAD_H
#define REX_WAD_H

typedef enum {
    WAD_KIND_UNKNOWN = 0,
    WAD_KIND_IWAD,
    WAD_KIND_PWAD
} wad_kind_t;

/* Explicit names take precedence over the shared search path. The caller
 * owns returned paths. map_hint is -1 (unknown), 0 (ExMy), or 1 (MAPxx). */
char *rex_wad_resolve(const char *name, wad_kind_t *kind, int *map_hint);
char *rex_wad_find_base(int has_mods, int map_hint);

/* Emit one tab-delimited kind and absolute path per game or mod. */
void rex_wad_list(void);

#endif
