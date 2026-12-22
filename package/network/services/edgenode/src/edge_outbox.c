#include "edge_memory.h"

#include <stdlib.h>
#include <string.h>

static size_t outbox_bucket(const uint8_t message_id[16]) {
    uint32_t hash = 2166136261U;
    for (size_t index = 0U; index < 16U; ++index) {
        hash ^= message_id[index];
        hash *= 16777619U;
    }
    return (size_t)(hash & (EDGE_OUTBOX_HASH_BUCKETS - 1U));
}

static edge_memory_message *find_message(const edge_memory_outbox *outbox,
                                         const uint8_t message_id[16]) {
    if (outbox == NULL || message_id == NULL)
        return NULL;
    for (edge_memory_message *item = outbox->buckets[outbox_bucket(message_id)];
         item != NULL; item = item->hash_next) {
        if (memcmp(item->message_id, message_id, 16U) == 0)
            return item;
    }
    return NULL;
}

void edge_memory_outbox_init(edge_memory_outbox *outbox, size_t maximum_bytes) {
    if (outbox == NULL)
        return;
    memset(outbox, 0, sizeof(*outbox));
    outbox->maximum_bytes = maximum_bytes;
}

void edge_memory_outbox_free(edge_memory_outbox *outbox) {
    if (outbox == NULL)
        return;
    edge_memory_message *current = outbox->head;
    while (current != NULL) {
        edge_memory_message *next = current->next;
        free(current);
        current = next;
    }
    const size_t maximum = outbox->maximum_bytes;
    memset(outbox, 0, sizeof(*outbox));
    outbox->maximum_bytes = maximum;
}

bool edge_memory_outbox_put(edge_memory_outbox *outbox, const uint8_t message_id[16],
                            const uint8_t *payload, size_t payload_size) {
    return edge_memory_outbox_put_priority(outbox, message_id, payload, payload_size,
                                           false);
}

bool edge_memory_outbox_put_priority(edge_memory_outbox *outbox,
                                     const uint8_t message_id[16],
                                     const uint8_t *payload, size_t payload_size,
                                     bool priority) {
    if (outbox == NULL || message_id == NULL || payload == NULL || payload_size == 0U ||
        payload_size > outbox->maximum_bytes ||
        outbox->bytes > outbox->maximum_bytes - payload_size)
        return false;
    if (find_message(outbox, message_id) != NULL)
        return true;

    edge_memory_message *item = malloc(sizeof(*item) + payload_size);
    if (item == NULL)
        return false;
    item->next = NULL;
    item->prev = NULL;
    item->hash_next = NULL;
    memcpy(item->message_id, message_id, 16U);
    item->payload_size = payload_size;
    item->sent_at_ms = 0U;
    item->timeout_retries = 0U;
    item->priority = priority;
    item->in_flight = false;
    memcpy(item->payload, payload, payload_size);

    const size_t bucket = outbox_bucket(message_id);
    item->hash_next = outbox->buckets[bucket];
    outbox->buckets[bucket] = item;

    if (!priority) {
        item->prev = outbox->tail;
        if (outbox->tail != NULL)
            outbox->tail->next = item;
        else
            outbox->head = item;
        outbox->tail = item;
    } else {
        edge_memory_message *after = outbox->priority_tail;
        edge_memory_message *before = after != NULL ? after->next : outbox->head;
        item->prev = after;
        item->next = before;
        if (after != NULL)
            after->next = item;
        else
            outbox->head = item;
        if (before != NULL)
            before->prev = item;
        else
            outbox->tail = item;
        outbox->priority_tail = item;
    }
    outbox->bytes += payload_size;
    ++outbox->count;
    return true;
}

const edge_memory_message *edge_memory_outbox_first(const edge_memory_outbox *outbox) {
    return outbox != NULL ? outbox->head : NULL;
}

const edge_memory_message *edge_memory_outbox_find(
    const edge_memory_outbox *outbox, const uint8_t message_id[16]) {
    return find_message(outbox, message_id);
}

const edge_memory_message *edge_memory_outbox_oldest_regular(
    const edge_memory_outbox *outbox) {
    if (outbox == NULL)
        return NULL;
    const edge_memory_message *candidate =
        outbox->priority_tail != NULL ? outbox->priority_tail->next : outbox->head;
    return candidate != NULL && !candidate->priority ? candidate : NULL;
}

const edge_memory_message *edge_memory_outbox_next(edge_memory_outbox *outbox,
                                                   uint64_t now_ms) {
    if (outbox == NULL)
        return NULL;
    for (edge_memory_message *item = outbox->head; item != NULL; item = item->next) {
        if (item->in_flight)
            continue;
        item->in_flight = true;
        item->sent_at_ms = now_ms;
        item->flight_next = outbox->flights;
        outbox->flights = item;
        ++outbox->in_flight;
        return item;
    }
    return NULL;
}

uint64_t edge_memory_outbox_deadline(const edge_memory_outbox *outbox, uint32_t timeout_ms) {
    if (!outbox || !outbox->flights || !timeout_ms)
        return 0U;
    uint64_t oldest = outbox->flights->sent_at_ms;
    for (const edge_memory_message *item = outbox->flights->flight_next; item;
         item = item->flight_next)
        if (item->sent_at_ms < oldest)
            oldest = item->sent_at_ms;
    return oldest > UINT64_MAX - timeout_ms ? UINT64_MAX : oldest + timeout_ms;
}

bool edge_memory_outbox_timed_out(const edge_memory_outbox *outbox,
                                  uint64_t now_ms, uint32_t timeout_ms) {
    if (!outbox || !timeout_ms)
        return false;
    for (const edge_memory_message *item = outbox->flights; item; item = item->flight_next)
        if (now_ms >= item->sent_at_ms && now_ms - item->sent_at_ms >= timeout_ms)
            return true;
    return false;
}

static void release_slot(edge_memory_outbox *outbox, edge_memory_message **slot) {
    edge_memory_message *item = *slot;
    *slot = item->flight_next;
    item->in_flight = false;
    item->sent_at_ms = 0U;
    --outbox->in_flight;
}

static void release_delivery(edge_memory_outbox *outbox, edge_memory_message *item) {
    if (!item->in_flight)
        return;
    edge_memory_message **slot = &outbox->flights;
    while (*slot != item)
        slot = &(*slot)->flight_next;
    release_slot(outbox, slot);
}

size_t edge_memory_outbox_retry_expired(edge_memory_outbox *outbox,
    uint64_t now_ms, uint32_t timeout_ms, uint8_t retry_limit) {
    if (outbox == NULL || timeout_ms == 0U) return 0U;
    for (const edge_memory_message *item = outbox->flights; item; item = item->flight_next) {
        if (now_ms >= item->sent_at_ms && now_ms - item->sent_at_ms >= timeout_ms &&
            item->timeout_retries >= retry_limit)
            return SIZE_MAX;
    }
    size_t retried = 0U;
    edge_memory_message **slot = &outbox->flights;
    while (*slot) {
        edge_memory_message *item = *slot;
        if (now_ms < item->sent_at_ms || now_ms - item->sent_at_ms < timeout_ms) {
            slot = &item->flight_next;
            continue;
        }
        release_slot(outbox, slot);
        ++item->timeout_retries;
        ++retried;
    }
    return retried;
}

bool edge_memory_outbox_retry(edge_memory_outbox *outbox,
                              const uint8_t message_id[16]) {
    edge_memory_message *item = find_message(outbox, message_id);
    if (item == NULL)
        return false;
    release_delivery(outbox, item);
    return true;
}

void edge_memory_outbox_reset(edge_memory_outbox *outbox) {
    if (outbox == NULL)
        return;
    for (edge_memory_message *item = outbox->head; item != NULL; item = item->next) {
        item->in_flight = false;
        item->sent_at_ms = 0U;
        item->timeout_retries = 0U;
    }
    outbox->in_flight = 0U;
    outbox->flights = NULL;
}

bool edge_memory_outbox_ack(edge_memory_outbox *outbox, const uint8_t message_id[16]) {
    if (outbox == NULL || message_id == NULL)
        return false;
    const size_t bucket = outbox_bucket(message_id);
    edge_memory_message *hash_prev = NULL;
    edge_memory_message *current = outbox->buckets[bucket];
    while (current != NULL && memcmp(current->message_id, message_id, 16U) != 0) {
        hash_prev = current;
        current = current->hash_next;
    }
    if (current == NULL)
        return false;
    if (hash_prev != NULL)
        hash_prev->hash_next = current->hash_next;
    else
        outbox->buckets[bucket] = current->hash_next;

    if (outbox->priority_tail == current)
        outbox->priority_tail = current->prev;
    if (current->prev != NULL)
        current->prev->next = current->next;
    else
        outbox->head = current->next;
    if (current->next != NULL)
        current->next->prev = current->prev;
    else
        outbox->tail = current->prev;
    outbox->bytes -= current->payload_size;
    --outbox->count;
    release_delivery(outbox, current);
    free(current);
    return true;
}
