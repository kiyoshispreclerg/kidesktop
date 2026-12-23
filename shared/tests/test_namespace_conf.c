/* Unit tests for xis_namespace_conf: defaults, parsing, and the
 * capability name table. Run by `make -C shared/tests check`. */
#include "xis_namespace.h"
#include "xis_namespace_conf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;

#define CHECK(cond, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
        fprintf(stderr, __VA_ARGS__); \
        fprintf(stderr, "\n"); \
        failures++; \
    } \
} while (0)

static void write_conf(const char *dir, const char *text)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/namespace-types.conf", dir);
    FILE *f = fopen(path, "w");
    if (!f) {
        perror(path);
        exit(1);
    }
    fputs(text, f);
    fclose(f);
}

int main(void)
{
    char dir[] = "/tmp/xis-ns-conf-test-XXXXXX";
    if (!mkdtemp(dir)) {
        perror("mkdtemp");
        return 1;
    }
    setenv("XDG_CONFIG_HOME", dir, 1);

    XisNsType types[XIS_NS_TYPES_MAX];

    /* No file: the built-in defaults, neither with admin. */
    int n = xis_ns_types_load(types, XIS_NS_TYPES_MAX);
    CHECK(n == 2, "defaults: got %d types", n);
    CHECK(!strcmp(types[0].name, "Restricted") && types[0].capabilities == 0,
          "defaults: first is %s/%#x", types[0].name, types[0].capabilities);
    CHECK(!strcmp(types[1].name, "Complete") &&
          types[1].capabilities == (XIS_NS_CAP_ALL & ~XIS_NS_CAP_ADMIN),
          "defaults: second is %s/%#x", types[1].name, types[1].capabilities);

    /* A real file: spaces/accents in names, commas, comments, an
     * unknown capability (whole line skipped), a duplicate name
     * (first wins), admin only when written explicitly. */
    write_conf(dir,
        "# my types\n"
        "\n"
        "Restrito =\n"
        "Meu tipo = shape, xinput\n"
        "Acentuado \xc3\xa9 = transparency\n"
        "Quebrado = shape voar\n"
        "Meu tipo = admin\n"
        "Admin = superpower\n"
        "sem igual shape\n");
    n = xis_ns_types_load(types, XIS_NS_TYPES_MAX);
    CHECK(n == 4, "file: got %d types", n);
    CHECK(!strcmp(types[0].name, "Restrito") && types[0].capabilities == 0,
          "file: [0] %s/%#x", types[0].name, types[0].capabilities);
    CHECK(!strcmp(types[1].name, "Meu tipo") &&
          types[1].capabilities == (XIS_NS_CAP_SHAPE | XIS_NS_CAP_INPUT),
          "file: [1] %s/%#x", types[1].name, types[1].capabilities);
    CHECK(types[2].capabilities == XIS_NS_CAP_TRANSPARENCY,
          "file: [2] %s/%#x", types[2].name, types[2].capabilities);
    CHECK(!strcmp(types[3].name, "Admin") &&
          types[3].capabilities == XIS_NS_CAP_ADMIN,
          "file: [3] %s/%#x", types[3].name, types[3].capabilities);

    /* max is honoured. */
    n = xis_ns_types_load(types, 2);
    CHECK(n == 2, "max: got %d types", n);

    /* A file with nothing usable falls back to the defaults rather
     * than offering no container at all. */
    write_conf(dir, "# only a comment\nQuebrado = voar\n");
    n = xis_ns_types_load(types, XIS_NS_TYPES_MAX);
    CHECK(n == 2 && !strcmp(types[0].name, "Restricted"),
          "fallback: got %d types, first %s", n, types[0].name);

    /* Capability names round-trip; junk does not parse. */
    const uint32_t bits[] = {
        XIS_NS_CAP_MOUSE_MOTION, XIS_NS_CAP_SHAPE, XIS_NS_CAP_TRANSPARENCY,
        XIS_NS_CAP_INPUT, XIS_NS_CAP_KEYBOARD, XIS_NS_CAP_ADMIN,
    };
    for (size_t i = 0; i < sizeof(bits) / sizeof(bits[0]); i++) {
        const char *name = xis_ns_capability_name(bits[i]);
        uint32_t parsed = 0;
        CHECK(name && xis_ns_capability_parse(name, &parsed) == 0 && parsed == bits[i],
              "capability %#x round-trip via %s", bits[i], name ? name : "(null)");
    }
    uint32_t parsed;
    CHECK(xis_ns_capability_parse("voar", &parsed) != 0, "unknown capability parsed");
    CHECK(xis_ns_capability_name(0) == NULL, "capability 0 has a name");
    CHECK(xis_ns_capability_name(XIS_NS_CAP_SHAPE | XIS_NS_CAP_INPUT) == NULL,
          "combined capabilities have a name");

    /* Save/load round-trip, admin written once under its own name. */
    {
        XisNsType saved[2] = {
            { "Meu tipo", XIS_NS_CAP_SHAPE | XIS_NS_CAP_ADMIN },
            { "Vazio", 0 },
        };
        CHECK(xis_ns_types_save(saved, 2) == 0, "save failed");
        n = xis_ns_types_load(types, XIS_NS_TYPES_MAX);
        CHECK(n == 2 && !strcmp(types[0].name, "Meu tipo") &&
              types[0].capabilities == (XIS_NS_CAP_SHAPE | XIS_NS_CAP_ADMIN) &&
              !strcmp(types[1].name, "Vazio") && types[1].capabilities == 0,
              "save round-trip: got %d types", n);
    }

    char path[512];
    snprintf(path, sizeof(path), "%s/namespace-types.conf", dir);
    unlink(path);
    char backup[560];
    snprintf(backup, sizeof(backup), "%s.backup", path);
    unlink(backup);
    rmdir(dir);

    if (failures) {
        fprintf(stderr, "xis_namespace_conf: %d failure(s)\n", failures);
        return 1;
    }
    printf("xis_namespace_conf: all tests passed\n");
    return 0;
}
