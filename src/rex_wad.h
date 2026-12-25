#ifndef REX_WAD_H
#define REX_WAD_H

typedef enum {
    WAD_KIND_UNKNOWN = 0,
    WAD_KIND_IWAD,
    WAD_KIND_PWAD
} wad_kind_t;

/* Mods may have no maps or contain both naming schemes. */
enum { WAD_EPISODE = 1, WAD_NUMBERED = 2 };

/* Explicit names take precedence over the shared search path. The caller
 * owns returned paths. map_hint combines the map flags above. */
char *rex_wad_resolve(const char *name, wad_kind_t *kind, int *map_hint);
char *rex_wad_find_base(int has_mods, int map_hint);

/* Emit one tab-delimited kind and absolute path per game or mod. */
void rex_wad_list(void);

#endif
