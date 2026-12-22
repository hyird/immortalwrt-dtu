#include "edge_modbus_gateway_map.h"

#include <errno.h>
#include <float.h>
#include <math.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(double) == sizeof(uint64_t), "gateway requires 64-bit double");
_Static_assert(sizeof(float) == sizeof(uint32_t), "gateway requires 32-bit float");

/* Keep integer samples exact until a floating-point mapping requires conversion. */
static bool native_value(edge_gateway_point *point, const iot_edge_v1_ScalarValue *sample) {
    const unsigned type = point->encoding.native_type;
    const unsigned tag = sample->which_value;
    if (type == EDGE_GATEWAY_BOOL) {
        if (tag != iot_edge_v1_ScalarValue_bool_value_tag) return false;
        point->native_bits = sample->value.bool_value ? 1 : 0;
        return true;
    }
    double number = 0;
    switch (tag) {
    case iot_edge_v1_ScalarValue_signed_value_tag:
        if (type == EDGE_GATEWAY_FLOAT32 || type == EDGE_GATEWAY_DOUBLE)
            number = (double)sample->value.signed_value;
        break;
    case iot_edge_v1_ScalarValue_unsigned_value_tag:
        if (type == EDGE_GATEWAY_FLOAT32 || type == EDGE_GATEWAY_DOUBLE)
            number = (double)sample->value.unsigned_value;
        break;
    case iot_edge_v1_ScalarValue_double_value_tag:
        number = sample->value.double_value;
        break;
    case iot_edge_v1_ScalarValue_decimal_value_tag: {
        char *end;
        errno = 0;
        number = strtod(sample->value.decimal_value, &end);
        if (errno || end == sample->value.decimal_value || *end) return false;
        break;
    }
    default:
        return false;
    }
    if (!isfinite(number)) return false;
    if (type == EDGE_GATEWAY_FLOAT32) {
        if (fabs(number) > FLT_MAX) return false;
        const float value = (float)number;
        if (!isfinite(value)) return false;
        uint32_t bits; memcpy(&bits, &value, sizeof(bits)); point->native_bits = bits;
        return true;
    }
    if (type == EDGE_GATEWAY_DOUBLE) {
        memcpy(&point->native_bits, &number, sizeof(number));
        return true;
    }
    const bool signed_type = type == EDGE_GATEWAY_INT16 || type == EDGE_GATEWAY_INT32 || type == EDGE_GATEWAY_INT64;
    const unsigned width = native_words(type) * 16;
    if (!width || width > 64) return false;
    if (signed_type) {
        const int64_t maximum = width == 64 ? INT64_MAX : (INT64_C(1) << (width - 1)) - 1;
        const int64_t minimum = width == 64 ? INT64_MIN : -(INT64_C(1) << (width - 1));
        int64_t value;
        if (tag == iot_edge_v1_ScalarValue_signed_value_tag) {
            if (sample->value.signed_value < minimum || sample->value.signed_value > maximum) return false;
            value = sample->value.signed_value;
        } else if (tag == iot_edge_v1_ScalarValue_unsigned_value_tag) {
            if (sample->value.unsigned_value > (uint64_t)maximum) return false;
            value = (int64_t)sample->value.unsigned_value;
        } else {
            if (trunc(number) != number || number < -(ldexp(1.0, (int)width - 1)) ||
                number >= ldexp(1.0, (int)width - 1)) return false;
            value = (int64_t)number;
        }
        point->native_bits = (uint64_t)value;
    } else {
        const uint64_t maximum = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
        if (tag == iot_edge_v1_ScalarValue_unsigned_value_tag) {
            if (sample->value.unsigned_value > maximum) return false;
            point->native_bits = sample->value.unsigned_value;
        } else if (tag == iot_edge_v1_ScalarValue_signed_value_tag) {
            if (sample->value.signed_value < 0 || (uint64_t)sample->value.signed_value > maximum) return false;
            point->native_bits = (uint64_t)sample->value.signed_value;
        } else {
            if (trunc(number) != number || number < 0 || number >= ldexp(1.0, (int)width)) return false;
            point->native_bits = (uint64_t)number;
        }
    }
    if (width < 64) point->native_bits &= (UINT64_C(1) << width) - 1;
    return true;
}

void edge_modbus_gateway_update(edge_modbus_gateway *gateway, const uint8_t platform[16],
                                const edge_acquisition_sample *sample, uint64_t now_ms) {
    if (!gateway)
        return;
    if (!sample) {
        for (size_t i = 0; i < gateway->count; ++i)
            if (!memcmp(gateway->points[i].platform, platform, 16)) {
                gateway->points[i].native_quality = 2;
                if (gateway->points[i].encoding.derived)
                    gateway->points[i].native_bits = 0;
            }
        return;
    }
    const size_t slot =
        edge_gateway_find(gateway, platform, sample->device_id, sample->element_id);
    if (slot == gateway->count || !gateway->points[slot].active)
        return;
    edge_gateway_point *point = &gateway->points[slot];
    point->native_quality = 2;
    point->native_bits = 0;
    point->received_at_ms = now_ms;
    point->observed_at_ms = sample->observed_at_ms > 0 ? (uint64_t)sample->observed_at_ms : 0;
    if (sample->valid && native_value(point, &sample->value))
        point->native_quality = 1;
}

static uint16_t point_quality(const edge_gateway_point *point, uint64_t now_ms) {
    const uint16_t quality = point->native_quality;
    return quality == 1 && now_ms >= point->received_at_ms &&
                   now_ms - point->received_at_ms >= (uint64_t)point->timeout_sec * 1000
               ? 3
               : quality;
}

static void point_layout(iot_edge_v1_ModbusGatewayPoint *output, const edge_gateway_point *point) {
    output->value_type = point->encoding.native_type;
    output->has_mapping = point->active && native_words(point->encoding.native_type);
    snprintf(output->register_type, sizeof(output->register_type), "%s",
             !output->has_mapping ? "" :
             point->encoding.native_type == EDGE_GATEWAY_BOOL ? "DISCRETE_INPUT" : "HOLDING_REGISTER");
    output->value_address = output->has_mapping ? point->value_address : 0;
    output->value_words = output->has_mapping ? native_words(point->encoding.native_type) : 0;
}

static bool format_native_value(unsigned type, uint64_t bits, char *output, size_t size) {
    switch (type) {
    case EDGE_GATEWAY_BOOL:
        snprintf(output, size, "%s", bits ? "true" : "false"); break;
    case EDGE_GATEWAY_INT16: case EDGE_GATEWAY_INT32: case EDGE_GATEWAY_INT64: {
        int64_t value;
        if (type == EDGE_GATEWAY_INT16) {
            const uint16_t word = (uint16_t)bits;
            int16_t number; memcpy(&number, &word, sizeof(number)); value = number;
        } else if (type == EDGE_GATEWAY_INT32) {
            const uint32_t words = (uint32_t)bits;
            int32_t number; memcpy(&number, &words, sizeof(number)); value = number;
        } else memcpy(&value, &bits, sizeof(value));
        snprintf(output, size, "%" PRId64, value); break;
    }
    case EDGE_GATEWAY_UINT16: case EDGE_GATEWAY_UINT32: case EDGE_GATEWAY_UINT64:
        snprintf(output, size, "%" PRIu64, bits); break;
    case EDGE_GATEWAY_FLOAT32: {
        const uint32_t words = (uint32_t)bits;
        float value; memcpy(&value, &words, sizeof(value));
        if (!isfinite(value)) return false;
        snprintf(output, size, "%.9g", (double)value); break;
    }
    case EDGE_GATEWAY_DOUBLE: {
        double value; memcpy(&value, &bits, sizeof(value));
        if (!isfinite(value)) return false;
        snprintf(output, size, "%.17g", value); break;
    }
    default: return false;
    }
    return true;
}

bool edge_modbus_gateway_describe(const edge_modbus_gateway *gateway, const uint8_t platform[16],
                                  const uint8_t device[16], const char *element,
                                  iot_edge_v1_ModbusGatewayPoint *output, uint64_t now_ms) {
    if (!gateway)
        return false;
    const size_t i = edge_gateway_find(gateway, platform, device, element);
    if (i == gateway->count)
        return false;
    const edge_gateway_point *point = &gateway->points[i];
    output->address = (uint32_t)(i * EDGE_GATEWAY_SLOT_WORDS);
    output->words = EDGE_GATEWAY_SLOT_WORDS;
    point_layout(output, point);
    output->quality = point_quality(point, now_ms);
    output->observed_at_ms = (int64_t)point->observed_at_ms;
    snprintf(output->state, sizeof(output->state), "%s",
             point->ambiguous_write ? "ambiguous_write" : point->active ? "active" : "disabled");
    if (point->ambiguous_write) output->writable = false;
    output->value[0] = '\0';
    if (output->quality != 1 && output->quality != 3)
        return true;
    (void)format_native_value(point->encoding.native_type, point->native_bits,
                              output->value, sizeof(output->value));
    return true;
}

static uint16_t read_word(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static void write_word(uint8_t *p, uint16_t word) {
    p[0] = (uint8_t)(word >> 8);
    p[1] = (uint8_t)word;
}

static size_t reply_discrete(const edge_modbus_gateway *gateway, const uint8_t *request,
                             size_t size, uint8_t response[260]) {
    const unsigned start = size == 12 ? read_word(request + 8) : 0;
    const unsigned quantity = size == 12 ? read_word(request + 10) : 0;
    unsigned exception = size != 12 || !quantity || quantity > 2000 ? 3 : 0;
    if (!exception && (uint32_t)start + quantity > 65536U) exception = 2;
    if (exception) {
        write_word(response + 4, 3); response[7] |= 0x80;
        response[8] = (uint8_t)exception; return 9;
    }
    const unsigned bytes = (quantity + 7) / 8;
    write_word(response + 4, (uint16_t)(3 + bytes));
    response[8] = (uint8_t)bytes;
    memset(response + 9, 0, bytes);
    const uint32_t end = (uint32_t)start + quantity;
    for (uint32_t address = start; address < end && address < gateway->discrete_count; ++address)
        if (gateway->points[gateway->discrete[address]].native_bits)
            response[9 + (address - start) / 8] |= (uint8_t)(1U << ((address - start) % 8));
    return 9 + bytes;
}

/* Locate the first point span intersecting an address. */
static size_t holding_from(const edge_modbus_gateway *gateway, uint32_t start) {
    size_t low = 0, high = gateway->holding_count;
    while (low < high) {
        const size_t middle = low + (high - low) / 2;
        const edge_gateway_point *point = &gateway->points[gateway->holding[middle]];
        if ((uint32_t)point->value_address + native_words(point->encoding.native_type) <= start)
            low = middle + 1;
        else
            high = middle;
    }
    return low;
}

static void reply_holding(const edge_modbus_gateway *gateway, uint32_t start,
                           uint32_t quantity, uint8_t *output) {
    const uint32_t end = start + quantity;
    for (size_t i = holding_from(gateway, start); i < gateway->holding_count; ++i) {
        const edge_gateway_point *point = &gateway->points[gateway->holding[i]];
        const unsigned words = native_words(point->encoding.native_type);
        if (point->value_address >= end) break;
        const uint32_t first = start > point->value_address ? start : point->value_address;
        for (uint32_t address = first; address < end &&
             address < (uint32_t)point->value_address + words; ++address) {
            const unsigned offset = address - point->value_address;
            write_word(output + (address - start) * 2,
                       (uint16_t)(point->native_bits >> ((words - 1 - offset) * 16)));
        }
    }
}

static bool write_function(unsigned function) {
    return function == 5 || function == 6 || function == 15 || function == 16;
}

/* Full PDU validation precedes enumeration, including ignored addresses. */
static int write_bounds(const uint8_t *request, size_t size, uint32_t *start,
                         uint32_t *quantity) {
    if (size < 12) return -3;
    *start = read_word(request + 8);
    const unsigned function = request[7];
    if (function == 5 || function == 6) {
        if (size != 12) return -3;
        if (function == 5 && read_word(request + 10) != 0 &&
            read_word(request + 10) != 0xff00) return -3;
        *quantity = 1;
    } else if (function == 15 || function == 16) {
        *quantity = read_word(request + 10);
        if (size < 13 || !*quantity || *quantity > (function == 15 ? 1968U : 123U)) return -3;
        const unsigned bytes = function == 15 ? (*quantity + 7) / 8 : *quantity * 2;
        if (request[12] != bytes || size != 13 + bytes) return -3;
    } else return -1;
    return *start + *quantity <= 65536U ? 0 : -2;
}

/* Inverse scaling belongs only to the gateway's engineering-value API.
 * CommandRequest and its shared raw-value encoder retain their old semantics. */
static bool format_write_value(const edge_gateway_encoding *encoding, uint64_t bits,
                                char *output, size_t size) {
    const unsigned type = encoding->raw_type;
    if (type == EDGE_GATEWAY_INT64 || type == EDGE_GATEWAY_UINT64)
        return format_native_value(encoding->native_type, bits, output, size);
    double engineering;
    switch (encoding->native_type) {
    case EDGE_GATEWAY_DOUBLE:
        memcpy(&engineering, &bits, sizeof(engineering)); break;
    case EDGE_GATEWAY_FLOAT32: {
        const uint32_t words = (uint32_t)bits;
        float value; memcpy(&value, &words, sizeof(value));
        engineering = value; break;
    }
    case EDGE_GATEWAY_INT16: {
        const uint16_t word = (uint16_t)bits;
        int16_t value; memcpy(&value, &word, sizeof(value));
        engineering = value; break;
    }
    case EDGE_GATEWAY_INT32: {
        const uint32_t words = (uint32_t)bits;
        int32_t value; memcpy(&value, &words, sizeof(value));
        engineering = value; break;
    }
    case EDGE_GATEWAY_UINT16: case EDGE_GATEWAY_UINT32:
        engineering = (double)bits; break;
    default:
        return false;
    }
    if (!isfinite(engineering) || !isfinite(encoding->scale) || encoding->scale == 0)
        return false;
    double raw = engineering / encoding->scale;
    if (!isfinite(raw)) return false;
    double decoded;
    if (type == EDGE_GATEWAY_BCD || type == EDGE_GATEWAY_BCD_SIGNED) {
        if (!encoding->width || encoding->width > 8 || encoding->digits > 8)
            return false;
        const double factor = pow(10.0, encoding->digits);
        raw = round(engineering * factor);
        const double limit = type == EDGE_GATEWAY_BCD_SIGNED
            ? 8 * pow(10.0, encoding->width * 2 - 1)
            : pow(10.0, encoding->width * 2);
        if (!isfinite(raw) || fabs(raw) >= limit ||
            (type == EDGE_GATEWAY_BCD && raw < 0)) return false;
        decoded = raw / factor;
    } else {
        if (type == EDGE_GATEWAY_INT16 || type == EDGE_GATEWAY_INT32 ||
            type == EDGE_GATEWAY_UINT16 || type == EDGE_GATEWAY_UINT32) {
            const bool signed_type = type == EDGE_GATEWAY_INT16 || type == EDGE_GATEWAY_INT32;
            const double limit = ldexp(1.0, encoding->width * 8 - (signed_type ? 1 : 0));
            raw = round(raw);
            if (raw < (signed_type ? -limit : 0) || raw >= limit) return false;
        } else if (type == EDGE_GATEWAY_FLOAT32) {
            if (fabs(raw) > FLT_MAX) return false;
            raw = (float)raw;
        } else if (type == EDGE_GATEWAY_DOUBLE) {
            /* The raw encoder rejects strtod ERANGE, including subnormals. */
            if (raw != 0 && fabs(raw) < DBL_MIN) return false;
        } else {
            return false;
        }
        decoded = raw * encoding->scale;
        if (encoding->decimals >= 0 && encoding->decimals <= 9) {
            const double factor = pow(10.0, encoding->decimals);
            decoded = round(decoded * factor) / factor;
        }
    }
    if (!isfinite(decoded)) return false;
    /* Check what acquisition will expose, including decimal rounding and
     * Float32 narrowing, instead of silently truncating a requested setpoint. */
    if (encoding->native_type == EDGE_GATEWAY_FLOAT32) {
        if (fabs(decoded) > FLT_MAX || (double)(float)decoded != engineering) return false;
    } else if (fabs(decoded - engineering) >
               4 * DBL_EPSILON * fmax(fabs(decoded), fabs(engineering))) {
        return false;
    }
    if (type == EDGE_GATEWAY_BCD || type == EDGE_GATEWAY_BCD_SIGNED)
        snprintf(output, size, "%.*f", (int)encoding->digits, decoded);
    else if (type == EDGE_GATEWAY_INT16 || type == EDGE_GATEWAY_INT32 ||
             type == EDGE_GATEWAY_UINT16 || type == EDGE_GATEWAY_UINT32)
        snprintf(output, size, "%.0f", raw == 0 ? 0.0 : raw);
    else
        snprintf(output, size, type == EDGE_GATEWAY_FLOAT32 ? "%.9g" : "%.17g", raw);
    return true;
}

static void write_identity(const edge_gateway_point *point, edge_modbus_gateway_write *write) {
    memcpy(write->platform_id, point->platform, 16);
    memcpy(write->device_id, point->device, 16);
    strcpy(write->element_id, point->element);
    write->external_io = point->encoding.external_io;
}

int edge_modbus_gateway_next_write(const edge_modbus_gateway *gateway,
    const uint8_t *request, size_t size, uint32_t *cursor,
    edge_modbus_gateway_write *write, uint64_t now_ms) {
    uint32_t start, quantity;
    if (!gateway || !request || !cursor || !write) return -4;
    if (size < 8U || request[6] != (gateway->unit_id ? gateway->unit_id : 1U)) return -4;
    const int error = write_bounds(request, size, &start, &quantity);
    if (error) return error;
    if (*cursor >= quantity) return 0;
    const uint32_t end = start + quantity;
    const unsigned function = request[7];
    if (function == 5 || function == 15) {
        while (*cursor < quantity && start + *cursor < gateway->discrete_count) {
            const unsigned offset = (*cursor)++;
            const edge_gateway_point *point = &gateway->points[gateway->discrete[start + offset]];
            if (point->ambiguous_write) return -4;
            if (!point->encoding.writable) continue;
            const bool value = function == 5 ? read_word(request + 10) != 0
                : (request[13 + offset / 8] & (1U << (offset % 8))) != 0;
            write_identity(point, write);
            write->value[0] = value ? '1' : '0';
            write->value[1] = '\0';
            return 1;
        }
    } else {
        for (size_t i = holding_from(gateway, start + *cursor); i < gateway->holding_count; ++i) {
            const edge_gateway_point *point = &gateway->points[gateway->holding[i]];
            const unsigned words = native_words(point->encoding.native_type);
            const uint32_t point_end = (uint32_t)point->value_address + words;
            if (point->value_address >= end) break;
            *cursor = (point_end < end ? point_end : end) - start;
            if (point->ambiguous_write) return -4;
            if (!point->encoding.writable) continue;
            const uint32_t first = start > point->value_address ? start : point->value_address;
            const uint32_t last = end < point_end ? end : point_end;
            const bool full = first == point->value_address && last == point_end;
            if (!full && point_quality(point, now_ms) != 1) return -4;
            uint64_t bits = full ? 0 : point->native_bits;
            for (uint32_t address = first; address < last; ++address) {
                const unsigned shift = (words - 1 - (address - point->value_address)) * 16;
                const uint16_t value = read_word(request + (function == 6 ? 10 : 13 + (address - start) * 2));
                bits = (bits & ~(UINT64_C(0xffff) << shift)) | ((uint64_t)value << shift);
            }
            write_identity(point, write);
            if (!format_write_value(&point->encoding, bits, write->value, sizeof(write->value))) return -3;
            return 1;
        }
    }
    *cursor = quantity;
    return 0;
}

static size_t reply_write(const edge_modbus_gateway *gateway, const uint8_t *request,
                           size_t size, uint8_t response[260], uint64_t now_ms) {
    uint32_t cursor = 0;
    int result;
    edge_modbus_gateway_write write;
    while ((result = edge_modbus_gateway_next_write(gateway, request, size, &cursor,
                                                    &write, now_ms)) > 0) {}
    if (result < 0) {
        write_word(response + 4, 3);
        response[7] |= 0x80;
        response[8] = (uint8_t)-result;
        return 9;
    }
    write_word(response + 4, 6);
    memcpy(response + 8, request + 8, 4);
    return 12;
}

bool edge_modbus_gateway_set_unit_id(edge_modbus_gateway *gateway, uint32_t unit_id) {
    if (!gateway || unit_id > 247U) return false;
    gateway->unit_id = unit_id ? (uint8_t)unit_id : 1U;
    return true;
}

size_t edge_modbus_gateway_reply(const edge_modbus_gateway *gateway, const uint8_t *request,
                                 size_t size, uint8_t response[260], uint64_t now_ms) {
    if (!gateway || size < 8 || size > 260 || read_word(request + 2) ||
        read_word(request + 4) != size - 6 ||
        request[6] != (gateway->unit_id ? gateway->unit_id : 1U))
        return 0;
    memcpy(response, request, 8);
    if (write_function(request[7])) return reply_write(gateway, request, size, response, now_ms);
    if (request[7] == 1 || request[7] == 2) return reply_discrete(gateway, request, size, response);
    uint8_t exception = 0;
    uint16_t start = 0, quantity = 0;
    if (request[7] != 3 && request[7] != 4)
        exception = 1;
    else if (size != 12)
        exception = 3;
    else {
        start = read_word(request + 8);
        quantity = read_word(request + 10);
        if (!quantity || quantity > 125)
            exception = 3;
        else if ((uint32_t)start + quantity > 65536U)
            exception = 2;
    }
    if (exception) {
        write_word(response + 4, 3);
        response[7] |= 0x80;
        response[8] = exception;
        return 9;
    }
    write_word(response + 4, (uint16_t)(3 + 2 * quantity));
    response[8] = (uint8_t)(2 * quantity);
    memset(response + 9, 0, quantity * 2);
    reply_holding(gateway, start, quantity, response + 9);
    return 9 + 2 * quantity;
}
