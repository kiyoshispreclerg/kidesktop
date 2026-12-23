/* xis_namespace_conf - the container types a launcher offers under
 * "New container ...": a name and the capability set a fresh
 * transient namespace of that type is created with.
 *
 * The types live in $XDG_CONFIG_HOME/namespace-types.conf (fallback
 * ~/.config/namespace-types.conf), one type per line:
 *
 *   # comment
 *   Restricted =
 *   Complete = mouse-motion shape transparency xinput xkeyboard
 *   My type = shape, xinput
 *
 * The name is a label for humans -- spaces and accents are fine, it
 * is never the namespace's own name (that is generated at launch).
 * Capabilities are the six protocol bits by name, separated by
 * spaces or commas; an empty list is a fully restricted container.
 * A line naming an unknown capability is skipped whole rather than
 * silently launching with fewer permissions than it says, and a
 * repeated name keeps its first definition.
 *
 * This file is the format's only definition: launchers read it
 * through xis_ns_types_load() when a menu opens, and kiconf's type
 * editor writes the same lines back. When the file is missing, or
 * holds no usable type, the built-in defaults below are offered, so
 * the menu works before anyone configures anything.
 */
#ifndef XIS_NAMESPACE_CONF_H
#define XIS_NAMESPACE_CONF_H

#include <stddef.h>
#include <stdint.h>

#define XIS_NS_TYPE_NAME_MAX 64
#define XIS_NS_TYPES_MAX 32

typedef struct {
    char name[XIS_NS_TYPE_NAME_MAX];
    uint32_t capabilities; /* XIS_NS_CAP_* bits, xis_namespace.h */
} XisNsType;

/* Where the types are read from (and where kiconf writes them). */
void xis_ns_conf_path(char *out, size_t outsz);

/* Fills up to `max` types and returns how many. The file is re-read
 * on every call -- this runs at menu-open time, and a type edited in
 * kiconf should apply without restarting the launcher. */
int xis_ns_types_load(XisNsType *out, int max);

/* Writes `n` types back to the file xis_ns_conf_path() names, one
 * "name = cap cap" line each, through the safefile atomic write
 * (previous contents kept as .backup). Comments and hand formatting
 * in the old file are not preserved -- the file is the editor's from
 * the first save on. Returns 0 on success, -1 on failure (errno set).
 * The parent directory must exist; creating it is the caller's job. */
int xis_ns_types_save(const XisNsType *types, int n);

/* Capability name <-> bit, for the config file and for kiconf's
 * checkboxes. Names: "mouse-motion", "shape", "transparency",
 * "xinput", "xkeyboard", "admin" (also accepted: "superpower").
 * xis_ns_capability_parse() returns 0 and stores the bit, or -1 for
 * an unknown name. xis_ns_capability_name() returns NULL for a value
 * that is not exactly one known bit. */
int xis_ns_capability_parse(const char *name, uint32_t *cap_out);
const char *xis_ns_capability_name(uint32_t cap);

#endif /* XIS_NAMESPACE_CONF_H */
