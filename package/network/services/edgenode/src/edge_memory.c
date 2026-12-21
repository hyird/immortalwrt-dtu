#include "edge_memory.h"

#include <stdlib.h>
#include <string.h>

#include "edge_sha256.h"

void edge_memory_config_free(edge_memory_config_set *set) {
    if (set == NULL)
        return;
    if (set->items != NULL) {
        for (uint32_t index = 0; index < set->item_count; ++index)
            free(set->items[index].payload);
        free(set->items);
    }
    memset(set, 0, sizeof(*set));
}

/* The snapshot digest covers the ordered item digests, not arrival order. */
static bool verify_digest(const edge_memory_config_set *set) {
    if (set->received_count != set->item_count)
        return false;
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    bool ok = edge_sha256_starts(&sha, 0) == 0;
    for (uint32_t index = 0; ok && index < set->item_count; ++index)
        ok = edge_sha256_update(&sha, set->items[index].digest, 32U) == 0;
    uint8_t actual[32];
    ok = ok && edge_sha256_finish(&sha, actual) == 0 &&
         memcmp(actual, set->digest, sizeof(actual)) == 0;
    mbedtls_sha256_free(&sha);
    return ok;
}

bool edge_memory_config_begin(edge_memory_config_set *staging, uint64_t revision,
                              uint32_t item_count, const uint8_t digest[32]) {
    if (staging == NULL || digest == NULL || revision == 0U ||
        item_count > EDGE_MAX_CONFIG_ITEMS)
        return false;
    edge_memory_config_free(staging);
    if (item_count != 0U) {
        staging->items = calloc(item_count, sizeof(*staging->items));
        if (staging->items == NULL)
            return false;
    }
    staging->revision = revision;
    staging->item_count = item_count;
    memcpy(staging->digest, digest, 32U);
    staging->digest_valid = verify_digest(staging);
    return true;
}

void edge_memory_config_install(edge_memory_config_set *staging, uint32_t index,
                                edge_memory_config_item item) {
    edge_memory_config_item *slot = &staging->items[index];
    if (!slot->present)
        ++staging->received_count;
    free(slot->payload);
    *slot = item;
    slot->present = true;
    staging->digest_valid = verify_digest(staging);
}

bool edge_memory_config_put(edge_memory_config_set *staging, uint64_t revision,
                            uint32_t index, const uint8_t digest[32],
                            const uint8_t *payload, size_t payload_size) {
    if (staging == NULL || digest == NULL || payload == NULL || payload_size == 0U ||
        revision != staging->revision || index >= staging->item_count)
        return false;
    edge_memory_config_item item = {.payload = malloc(payload_size), .payload_size = payload_size};
    if (item.payload == NULL)
        return false;
    memcpy(item.payload, payload, payload_size);
    memcpy(item.digest, digest, sizeof(item.digest));
    edge_memory_config_install(staging, index, item);
    return true;
}

bool edge_memory_config_valid(const edge_memory_config_set *staging,
                              uint64_t revision, const uint8_t digest[32]) {
    return staging != NULL && digest != NULL && staging->revision == revision &&
           staging->digest_valid && memcmp(staging->digest, digest, 32U) == 0;
}

bool edge_memory_config_commit(edge_memory_config_set *active,
                               edge_memory_config_set *staging,
                               uint64_t revision, const uint8_t digest[32]) {
    if (active == NULL || !edge_memory_config_valid(staging, revision, digest))
        return false;
    edge_memory_config_free(active);
    *active = *staging;
    memset(staging, 0, sizeof(*staging));
    return true;
}
