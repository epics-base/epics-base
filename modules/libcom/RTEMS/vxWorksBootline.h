/* Local vxWorks BOOTROM parser. Kept independent of hardware for host checks. */
#ifndef EPICS_RTEMS_VXWORKS_BOOTLINE_H
#define EPICS_RTEMS_VXWORKS_BOOTLINE_H
#include <arpa/inet.h>
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct vxboot_config {
    char address[INET_ADDRSTRLEN], mask[INET_ADDRSTRLEN];
    char gateway[INET_ADDRSTRLEN], server[256], hostname[64];
    char bootfile[512], script[512], export_path[256];
};

static int vxboot_copy(char *out, size_t capacity, const char *start, size_t length)
{
    if (length >= capacity) return -1;
    memcpy(out, start, length);
    out[length] = '\0';
    return 0;
}

/* Return 1 when found, 0 when absent, -1 for an oversized field. */
static int vxboot_field(const char *line, const char *key, char *out, size_t capacity)
{
    const char *p = line;
    size_t n = strlen(key);
    out[0] = '\0';
    while (*p) {
        const char *end;
        while (isspace((unsigned char)*p)) ++p;
        end = p;
        while (*end && !isspace((unsigned char)*end)) ++end;
        if ((size_t)(end-p) >= n && strncmp(p, key, n) == 0)
            return vxboot_copy(out, capacity, p+n, (size_t)(end-p)-n) ? -1 : 1;
        p = end;
    }
    return 0;
}

static int vxboot_unicast(const char *text)
{
    struct in_addr a;
    uint32_t v;
    if (inet_pton(AF_INET, text, &a) != 1) return 0;
    v = ntohl(a.s_addr);
    return v != 0 && (v >> 24) != 127 && (v >> 24) < 224;
}

static int vxboot_static_valid(const struct vxboot_config *cfg)
{
    struct in_addr a;
    uint32_t mask, inverse;
    if (!vxboot_unicast(cfg->address) || inet_pton(AF_INET, cfg->mask, &a) != 1)
        return 0;
    mask = ntohl(a.s_addr);
    inverse = ~mask;
    if (!mask || (inverse & (inverse + 1u))) return 0;
    return !cfg->gateway[0] || vxboot_unicast(cfg->gateway);
}

static int vxboot_parse(const char *line, struct vxboot_config *cfg)
{
    char field[512], startup[512];
    const char *p, *end, *colon;
    memset(cfg, 0, sizeof(*cfg));
    if (!line || strncmp(line, "fei(", 4) != 0) return -1;
    p = strchr(line, ')');
    if (!p) return -1;
    ++p;
    end = p;
    while (*end && !isspace((unsigned char)*end)) ++end;
    colon = memchr(p, ':', (size_t)(end-p));
    if (colon) {
        if (vxboot_copy(cfg->server, sizeof(cfg->server), p, (size_t)(colon-p)) ||
            vxboot_copy(cfg->bootfile, sizeof(cfg->bootfile), colon+1, (size_t)(end-colon-1))) return -1;
    }
    if (vxboot_field(line, "h=", field, sizeof(field)) < 0) return -1;
    if (*field && vxboot_copy(cfg->server, sizeof(cfg->server), field, strlen(field))) return -1;
    if (vxboot_field(line, "tn=", cfg->hostname, sizeof(cfg->hostname)) < 0 ||
        vxboot_field(line, "g=", cfg->gateway, sizeof(cfg->gateway)) < 0 ||
        vxboot_field(line, "e=", field, sizeof(field)) < 0) return -1;
    if (!strcmp(cfg->gateway, "0.0.0.0")) cfg->gateway[0] = '\0';
    p = strchr(field, ':');
    if (p) {
        uint32_t mask = 0;
        size_t i;
        struct in_addr a;
        if (vxboot_copy(cfg->address, sizeof(cfg->address), field, (size_t)(p-field))) return -1;
        ++p;
        if (strlen(p) != 8) return -1;
        for (i=0; i<8; ++i) {
            unsigned char c = (unsigned char)p[i];
            unsigned digit;
            if (c >= '0' && c <= '9') digit = c-'0';
            else if (c >= 'a' && c <= 'f') digit = c-'a'+10;
            else if (c >= 'A' && c <= 'F') digit = c-'A'+10;
            else return -1;
            mask = (mask << 4) | digit;
        }
        a.s_addr = htonl(mask);
        if (!inet_ntop(AF_INET, &a, cfg->mask, sizeof(cfg->mask))) return -1;
    } else if (vxboot_copy(cfg->address, sizeof(cfg->address), field, strlen(field))) return -1;

    if (vxboot_field(line, "s=", startup, sizeof(startup)) < 0) return -1;
    if (!*startup) return 0;
    p = startup;
    if (*p != '/' && (colon = strchr(p, ':')) != NULL) {
        if (vxboot_copy(cfg->server, sizeof(cfg->server), p, (size_t)(colon-p))) return -1;
        p = colon+1;
    }
    colon = strchr(p, ':');
    if (*p == '/' && colon) {
        int n;
        if (vxboot_copy(cfg->export_path, sizeof(cfg->export_path), p, (size_t)(colon-p))) return -1;
        ++colon;
        while (*colon == '/') ++colon;
        n = snprintf(cfg->script, sizeof(cfg->script), "%s/%s", cfg->export_path, colon);
        if (n < 0 || (size_t)n >= sizeof(cfg->script)) return -1;
    } else {
        int n;
        if (*p == '/') {
            if (vxboot_copy(cfg->script, sizeof(cfg->script), p, strlen(p))) return -1;
        } else {
            const char *slash = strrchr(cfg->bootfile, '/');
            if (cfg->bootfile[0] != '/' || !slash) return -1;
            n = snprintf(cfg->script, sizeof(cfg->script), "%.*s/%s",
                         (int)(slash-cfg->bootfile), cfg->bootfile, p);
            if (n < 0 || (size_t)n >= sizeof(cfg->script)) return -1;
        }
        end = strchr(cfg->script+1, '/');
        if (!end || vxboot_copy(cfg->export_path, sizeof(cfg->export_path),
                               cfg->script, (size_t)(end-cfg->script))) return -1;
    }
    return *cfg->server ? 0 : -1;
}
#endif
