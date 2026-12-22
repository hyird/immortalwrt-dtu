#include "edge_modbus_gateway_map.h"
#include "edge_sha256.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include "edge_syslog.h"
#include <unistd.h>
#endif

#define EDGE_GATEWAY_INVALID_INDEX UINT16_MAX

static void clear_point_index(edge_modbus_gateway *gateway) {
    for (size_t i = 0; i < EDGE_GATEWAY_HASH_BUCKETS; ++i)
        gateway->buckets[i] = EDGE_GATEWAY_INVALID_INDEX;
}

static size_t point_bucket(const uint8_t platform[16], const uint8_t device[16],
                           const char *element) {
    uint32_t hash = 2166136261U;
    for (size_t i = 0; i < 16U; ++i) {
        hash ^= platform[i];
        hash *= 16777619U;
    }
    for (size_t i = 0; i < 16U; ++i) {
        hash ^= device[i];
        hash *= 16777619U;
    }
    for (const unsigned char *p = (const unsigned char *)element; *p != 0U; ++p) {
        hash ^= *p;
        hash *= 16777619U;
    }
    return (size_t)(hash & (EDGE_GATEWAY_HASH_BUCKETS - 1U));
}

static void insert_point_index(edge_modbus_gateway *gateway, size_t slot) {
    edge_gateway_point *point = &gateway->points[slot];
    const size_t bucket = point_bucket(point->platform, point->device, point->element);
    point->hash_next = gateway->buckets[bucket];
    gateway->buckets[bucket] = (uint16_t)slot;
}

static void rebuild_point_index(edge_modbus_gateway *gateway) {
    clear_point_index(gateway);
    for (size_t slot = 0; slot < gateway->count; ++slot)
        insert_point_index(gateway, slot);
}

size_t edge_gateway_find(const edge_modbus_gateway *gateway, const uint8_t platform[16],
                         const uint8_t device[16], const char *element) {
    const size_t bucket = point_bucket(platform, device, element);
    for (uint16_t index = gateway->buckets[bucket];
         index != EDGE_GATEWAY_INVALID_INDEX && index < gateway->count;
         index = gateway->points[index].hash_next) {
        const edge_gateway_point *point = &gateway->points[index];
        if (!memcmp(point->platform, platform, 16) &&
            !memcmp(point->device, device, 16) &&
            !strcmp(point->element, element))
            return index;
    }
    return gateway->count;
}

static bool reserve_point(edge_modbus_gateway *gateway) {
    if (gateway->count < gateway->capacity)
        return true;
    const size_t capacity = gateway->capacity + 32 > EDGE_GATEWAY_MAX_POINTS
                                ? EDGE_GATEWAY_MAX_POINTS
                                : gateway->capacity + 32;
    if (capacity <= gateway->count)
        return false;
    void *points = realloc(gateway->points, capacity * sizeof(*gateway->points));
    if (!points)
        return false;
    gateway->points = points;
    gateway->capacity = capacity;
    return true;
}

/* Compact views contain only active, configured types, in persistent identity
 * order. The indices cost O(points), never a full 16-bit register image. */
static bool prepare_layout(edge_modbus_gateway *gateway) {
    size_t holding_count = 0, discrete_count = 0;
    uint32_t words = 0;
    for (size_t i = 0; i < gateway->count; ++i) {
        const edge_gateway_point *point = &gateway->points[i];
        const unsigned width = native_words(point->encoding.native_type);
        if (!point->active || !width) continue;
        if (point->encoding.native_type == EDGE_GATEWAY_BOOL)
            ++discrete_count;
        else {
            words += width;
            ++holding_count;
        }
    }
    if (words > 65536U || discrete_count > 65536U) return false;
    uint16_t *holding = holding_count ? malloc(holding_count * sizeof(*holding)) : NULL;
    uint16_t *discrete = discrete_count ? malloc(discrete_count * sizeof(*discrete)) : NULL;
    if ((holding_count && !holding) || (discrete_count && !discrete)) {
        free(holding);
        free(discrete);
        return false;
    }
    size_t h = 0, d = 0;
    words = 0;
    for (size_t i = 0; i < gateway->count; ++i) {
        edge_gateway_point *point = &gateway->points[i];
        point->value_address = 0;
        const unsigned width = native_words(point->encoding.native_type);
        if (!point->active || !width) continue;
        if (point->encoding.native_type == EDGE_GATEWAY_BOOL) {
            point->value_address = (uint16_t)d;
            discrete[d++] = (uint16_t)i;
        } else {
            point->value_address = (uint16_t)words;
            words += width;
            holding[h++] = (uint16_t)i;
        }
    }
    gateway->holding = holding;
    gateway->discrete = discrete;
    gateway->holding_count = holding_count;
    gateway->discrete_count = discrete_count;
    return true;
}

static void hex_write(FILE *file, const void *bytes, size_t count) {
    const unsigned char *p = bytes;
    for (size_t i = 0; i < count; ++i)
        fprintf(file, "%02x", p[i]);
}

static bool hex_read(const char *text, void *bytes, size_t count) {
    unsigned char *p = bytes;
    for (size_t i = 0; i < count; ++i) {
        const char *digits = "0123456789abcdef";
        const char *a = strchr(digits, text[i * 2]);
        const char *b = strchr(digits, text[i * 2 + 1]);
        if (!text[i * 2] || !text[i * 2 + 1] || !a || !b)
            return false;
        p[i] = (unsigned char)(((a - digits) << 4) | (b - digits));
    }
    return true;
}

static bool load_map(edge_modbus_gateway *gateway, const char *path) {
    clear_point_index(gateway);
    FILE *file = fopen(path, "rb");
    if (!file)
        return errno == ENOENT;
    char line[240];
    bool ok = fgets(line, sizeof(line), file) && !strcmp(line, "EDGEMB1\n");
    while (ok && fgets(line, sizeof(line), file)) {
        edge_gateway_point point = {0};
        const size_t size = strlen(line);
        if (gateway->count == EDGE_GATEWAY_MAX_POINTS || size < 69 || size > 195 ||
            line[32] != ' ' || line[65] != ' ' || line[size - 1] != '\n' || (size - 67) % 2) {
            ok = false;
            break;
        }
        const size_t length = (size - 67) / 2;
        ok = length && length <= 64 && hex_read(line, point.platform, 16) &&
             hex_read(line + 33, point.device, 16) && hex_read(line + 66, point.element, length) &&
             !memchr(point.element, 0, length);
        if (ok && edge_gateway_find(gateway, point.platform, point.device, point.element) !=
                      gateway->count)
            ok = false;
        if (ok)
            ok = reserve_point(gateway);
        if (ok) {
            const size_t slot = gateway->count++;
            gateway->points[slot] = point;
            insert_point_index(gateway, slot);
        }
    }
    if (ferror(file))
        ok = false;
    fclose(file);
    return ok;
}

bool edge_modbus_gateway_dirty(const edge_modbus_gateway *gateway) {
    return gateway && gateway->dirty;
}

bool edge_modbus_gateway_commit(edge_modbus_gateway *gateway, const char *path) {
    if (!gateway) return false;
    if (!gateway->dirty) return true;
    if (!path) return false;
    char temporary[512];
    if (snprintf(temporary, sizeof(temporary), "%s.tmp", path) >= (int)sizeof(temporary))
        return false;
    FILE *file = fopen(temporary, "wb");
    if (!file)
        return false;
    fputs("EDGEMB1\n", file);
    for (size_t i = 0; i < gateway->count; ++i) {
        const edge_gateway_point *point = &gateway->points[i];
        hex_write(file, point->platform, 16);
        fputc(' ', file);
        hex_write(file, point->device, 16);
        fputc(' ', file);
        hex_write(file, point->element, strlen(point->element));
        fputc('\n', file);
    }
    bool ok = !ferror(file) && fflush(file) == 0;
#ifdef _WIN32
    if (ok)
        ok = _commit(_fileno(file)) == 0;
#else
    if (ok)
        ok = fsync(fileno(file)) == 0;
#endif
    if (fclose(file))
        ok = false;
#ifdef _WIN32
    if (ok)
        ok = MoveFileExA(temporary, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    if (ok)
        ok = rename(temporary, path) == 0;
    if (ok) {
        char parent[512];
        snprintf(parent, sizeof(parent), "%s", path);
        char *slash = strrchr(parent, '/');
        if (slash) {
            if (slash == parent)
                slash[1] = 0;
            else
                *slash = 0;
        } else
            strcpy(parent, ".");
        const int fd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        /* rename is the commit boundary: after it succeeds, the live map must
         * also switch even if directory durability reporting fails. */
        if (fd < 0 || fsync(fd) != 0)
            edge_syslog(LOG_ERR, "Modbus map applied but directory sync failed: %s", strerror(errno));
        if (fd >= 0)
            close(fd);
    }
#endif
    if (ok)
        gateway->dirty = false;
    else
        remove(temporary);
    return ok;
}

static bool add_point(edge_modbus_gateway *gateway, const uint8_t platform[16],
                      const edge_gateway_definition *definition) {
    const char *element = definition->element;
    if (!element[0] || strlen(element) > 64) return false;
    const size_t slot = edge_gateway_find(gateway, platform, definition->device, element);
    if (slot == gateway->count) {
        if (!reserve_point(gateway)) return false;
        edge_gateway_point *point = &gateway->points[gateway->count++];
        *point = (edge_gateway_point){0};
        memcpy(point->platform, platform, 16);
        memcpy(point->device, definition->device, 16);
        strcpy(point->element, element);
        insert_point_index(gateway, slot);
        gateway->dirty = true;
    }
    edge_gateway_point *point = &gateway->points[slot];
    /* Keep the legacy read layout, but an identity-only command cannot select
     * a source. Passive definitions (including SL651) have no gateway writer. */
    if (point->active && (point->encoding.writable || definition->encoding.writable))
        point->ambiguous_write = true;
    point->active = true;
    point->encoding = definition->encoding;
    const uint32_t timeout = definition->owner->online_timeout_sec;
    point->timeout_sec = timeout ? timeout : 900;
    return true;
}

edge_modbus_gateway *edge_modbus_gateway_load(const char *path) {
    edge_modbus_gateway *gateway = calloc(1, sizeof(*gateway));
    if (!gateway)
        return NULL;
    if (!load_map(gateway, path)) {
        edge_modbus_gateway_free(gateway);
        return NULL;
    }
    return gateway;
}

edge_modbus_gateway *edge_modbus_gateway_prepare(const char *path,
                                                 const edge_acquisition_source *sources,
                                                 size_t count) {
    edge_modbus_gateway *gateway = edge_modbus_gateway_load(path);
    if (!gateway)
        return NULL;
    for (size_t s = 0; s < count; ++s) {
        const edge_runtime_config *config = sources[s].config;
        if (!config) continue;
        for (size_t i = 0; i < config->item_count; ++i) {
            edge_gateway_definition definition;
            if (!edge_gateway_define(config, &config->items[i], &definition, EDGE_GATEWAY_MAPPING))
                continue;
            /* Unsupported physical points still reserve their legacy sorting tokens.
             * Invalid derived rules have never occupied a slot. */
            if (definition.encoding.derived && !definition.encoding.native_type) continue;
            if (!add_point(gateway, sources[s].platform_id, &definition)) goto fail;
        }
    }
    if (prepare_layout(gateway)) return gateway;
fail:
    edge_modbus_gateway_free(gateway);
    return NULL;
}

static void free_layout(edge_modbus_gateway *gateway) {
    free(gateway->points);
    free(gateway->holding);
    free(gateway->discrete);
}

void edge_modbus_gateway_free(edge_modbus_gateway *gateway) {
    if (gateway) {
        free_layout(gateway);
        free(gateway);
    }
}

bool edge_modbus_gateway_digest(const edge_modbus_gateway *gateway,
                                const uint8_t platform[16], uint8_t digest[32]) {
    if (!gateway) return false;
    mbedtls_sha256_context context;
    mbedtls_sha256_init(&context);
    bool ok = edge_sha256_starts(&context, 0) == 0;
    for (size_t i = 0; ok && i < gateway->count; ++i) {
        const edge_gateway_point *point = &gateway->points[i];
        if (memcmp(point->platform, platform, 16)) continue;
        const uint8_t metadata[] = {
            (uint8_t)(i >> 8), (uint8_t)i, point->active ? 1 : 0,
            (uint8_t)point->encoding.native_type, (uint8_t)(point->value_address >> 8),
            (uint8_t)point->value_address,
            point->active ? (uint8_t)native_words(point->encoding.native_type) : 0,
            point->ambiguous_write ? 2 : point->encoding.writable ? 1 : 0
        };
        ok = edge_sha256_update(&context, metadata, sizeof(metadata)) == 0 &&
             edge_sha256_update(&context, point->device, 16) == 0 &&
             edge_sha256_update(&context, (const unsigned char *)point->element,
                                strlen(point->element) + 1) == 0;
    }
    if (ok) ok = edge_sha256_finish(&context, digest) == 0;
    mbedtls_sha256_free(&context);
    return ok;
}

void edge_gateway_snapshot_save(edge_gateway_snapshot *snapshot, const edge_modbus_gateway *map) {
    snapshot->count = map->count;
    snapshot->unit_id = map->unit_id;
    snapshot->dirty = map->dirty;
    if (map->count)
        memcpy(snapshot->points, map->points, map->count * sizeof(*map->points));
}

static edge_modbus_gateway *allocate_map(size_t count, uint8_t unit_id, bool dirty) {
    edge_modbus_gateway *map = calloc(1, sizeof(*map));
    if (!map) return NULL;
    if (count && !(map->points = malloc(count * sizeof(*map->points)))) {
        free(map);
        return NULL;
    }
    map->count = map->capacity = count;
    map->unit_id = unit_id;
    map->dirty = dirty;
    return map;
}

edge_modbus_gateway *edge_gateway_snapshot_load(const edge_gateway_snapshot *snapshot) {
    edge_modbus_gateway *map =
        allocate_map(snapshot->count, snapshot->unit_id, snapshot->dirty);
    if (!map) return NULL;
    if (map->count)
        memcpy(map->points, snapshot->points, map->count * sizeof(*map->points));
    rebuild_point_index(map);
    if (prepare_layout(map)) return map;
    edge_modbus_gateway_free(map);
    return NULL;
}

/* Settings changes do not replace the acquisition configuration. Carry the
 * current cache by identity, including invalidations since the helper fork. */
void edge_gateway_copy_samples(edge_modbus_gateway *map, const edge_modbus_gateway *live) {
    if (!live) return;
    for (size_t i = 0; i < map->count; ++i) {
        edge_gateway_point *point = &map->points[i];
        if (!point->active) continue;
        const size_t slot = edge_gateway_find(live, point->platform, point->device, point->element);
        if (slot == live->count) continue;
        const edge_gateway_point *source = &live->points[slot];
        if (!source->active || source->encoding.native_type != point->encoding.native_type)
            continue;
        point->native_quality = source->native_quality;
        point->native_bits = source->native_bits;
        point->observed_at_ms = source->observed_at_ms;
        point->received_at_ms = source->received_at_ms;
    }
}

bool edge_gateway_plan_order(const edge_modbus_gateway *gateway, const uint8_t platform[16],
                             const iot_edge_v1_ModbusGatewayOrder *order, edge_modbus_gateway **out) {
    *out = NULL;
    uint8_t digest[32];
    if (!gateway || order->expected_digest.size != sizeof(digest) ||
        order->addresses.size < 4 || order->addresses.size % 2 ||
        order->addresses.size > EDGE_GATEWAY_MAX_POINTS * 2 ||
        !edge_modbus_gateway_digest(gateway, platform, digest) ||
        memcmp(digest, order->expected_digest.bytes, sizeof(digest)))
        return false;
    const size_t count = order->addresses.size / 2;
    /* One bit per reserved slot; validate the entire permutation before I/O. */
    uint8_t selected[(EDGE_GATEWAY_MAX_POINTS + 7) / 8] = {0};
    bool discrete = false, changed = false;
    size_t previous = 0;
    for (size_t i = 0; i < count; ++i) {
        const unsigned address = ((unsigned)order->addresses.bytes[i * 2] << 8) |
                                  order->addresses.bytes[i * 2 + 1];
        const size_t slot = address / EDGE_GATEWAY_SLOT_WORDS;
        if (address % EDGE_GATEWAY_SLOT_WORDS || slot >= gateway->count ||
            !gateway->points[slot].active || !native_words(gateway->points[slot].encoding.native_type) ||
            memcmp(gateway->points[slot].platform, platform, 16) ||
            (selected[slot / 8] & (1U << (slot % 8))))
            return false;
        const bool point_discrete = gateway->points[slot].encoding.native_type == EDGE_GATEWAY_BOOL;
        if (i && discrete != point_discrete) return false;
        discrete = point_discrete;
        if (slot < previous) changed = true;
        previous = slot;
        selected[slot / 8] |= (uint8_t)(1U << (slot % 8));
    }
    /* Distinct selected slots in increasing order are already in place. */
    if (!changed) return true;
    edge_modbus_gateway *candidate = allocate_map(gateway->count, gateway->unit_id, true);
    if (!candidate) return false;
    size_t next = 0;
    for (size_t slot = 0; slot < gateway->count; ++slot) {
        size_t source = slot;
        if (selected[slot / 8] & (1U << (slot % 8))) {
            source = (((unsigned)order->addresses.bytes[next * 2] << 8) |
                       order->addresses.bytes[next * 2 + 1]) / EDGE_GATEWAY_SLOT_WORDS;
            ++next;
        }
        candidate->points[slot] = gateway->points[source];
    }
    if (!prepare_layout(candidate)) {
        edge_modbus_gateway_free(candidate);
        return false;
    }
    rebuild_point_index(candidate);
    *out = candidate;
    return true;
}

bool edge_modbus_gateway_reorder(edge_modbus_gateway *gateway, const char *path,
                                 const uint8_t platform[16],
                                 const iot_edge_v1_ModbusGatewayOrder *order) {
    edge_modbus_gateway *candidate;
    if (!edge_gateway_plan_order(gateway, platform, order, &candidate)) return false;
    if (!candidate) return true;
    if (!edge_modbus_gateway_commit(candidate, path)) {
        edge_modbus_gateway_free(candidate);
        return false;
    }
    free_layout(gateway);
    *gateway = *candidate;
    free(candidate);
    return true;
}

bool edge_modbus_gateway_export(const edge_modbus_gateway *gateway, const char *path) {
    FILE *file = fopen(path, "wb");
    if (!file)
        return false;
    fputs("platform_id,device_id,element_id,register_type,address,words\n", file);
    for (size_t i = 0; i < gateway->count; ++i) {
        const edge_gateway_point *point = &gateway->points[i];
        if (!point->active || !native_words(point->encoding.native_type))
            continue;
        hex_write(file, point->platform, 16);
        fputc(',', file);
        hex_write(file, point->device, 16);
        fputs(",\"", file);
        for (const char *p = point->element; *p; ++p) {
            if (*p == '"')
                fputc('"', file);
            fputc(*p, file);
        }
        fprintf(file, "\",%s,%u,%u\n",
                point->encoding.native_type == EDGE_GATEWAY_BOOL ? "DISCRETE_INPUT" : "HOLDING_REGISTER",
                point->value_address, native_words(point->encoding.native_type));
    }
    const bool ok = !ferror(file);
    return fclose(file) == 0 && ok;
}
