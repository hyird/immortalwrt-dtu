#include "edge_acquisition_scalar.h"
#include "edge_device_runtime.h"
#include "edge_industrial.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *name;
    enum { BOOLEAN, SIGNED_INT, UNSIGNED_INT, FLOATING, TEXT, METER_DECIMAL, METER_HEX } kind;
    size_t width;
} scalar_type;

static const scalar_type *lookup_type(const char *name) {
    static const scalar_type types[] = {
        {"BOOL", BOOLEAN, 1},
        {"INT16", SIGNED_INT, 2}, {"UINT16", UNSIGNED_INT, 2}, {"WORD", UNSIGNED_INT, 2},
        {"INT32", SIGNED_INT, 4}, {"UINT32", UNSIGNED_INT, 4}, {"DWORD", UNSIGNED_INT, 4},
        {"FLOAT", FLOATING, 4}, {"FLOAT32", FLOATING, 4}, {"REAL", FLOATING, 4},
        {"DOUBLE", FLOATING, 8}, {"LREAL", FLOATING, 8},
        {"INT8", SIGNED_INT, 1}, {"UINT8", UNSIGNED_INT, 1}, {"BYTE", UNSIGNED_INT, 1},
        {"INT64", SIGNED_INT, 8}, {"UINT64", UNSIGNED_INT, 8},
        {"STRING", TEXT, 0}, {"BCD", METER_DECIMAL, 0}, {"BCD_SIGNED", METER_DECIMAL, 0},
        {"HEX", METER_HEX, 0},
    };
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); ++i)
        if (!strcmp(name, types[i].name)) return &types[i];
    return NULL;
}

/* Each permutation is its own inverse. A byte swap leaves an odd tail alone. */
static void reorder(uint8_t *data, size_t size, const char *order) {
    if (!strcmp(order, "LITTLE_ENDIAN")) {
        for (size_t i = 0; i < size / 2; ++i) {
            const uint8_t byte = data[i];
            data[i] = data[size - 1 - i];
            data[size - 1 - i] = byte;
        }
    } else if (!strcmp(order, "BIG_ENDIAN_BYTE_SWAP")) {
        for (size_t i = 0; i + 1 < size; i += 2) {
            const uint8_t byte = data[i];
            data[i] = data[i + 1];
            data[i + 1] = byte;
        }
    } else if (!strcmp(order, "LITTLE_ENDIAN_BYTE_SWAP")) {
        const size_t words = size / 2;
        for (size_t i = 0; i < words / 2; ++i) {
            const size_t other = words - 1 - i;
            uint8_t word[2];
            memcpy(word, data + 2 * i, 2);
            memcpy(data + 2 * i, data + 2 * other, 2);
            memcpy(data + 2 * other, word, 2);
        }
    }
}

static bool decode_meter(const iot_edge_v1_IndustrialPointConfig *point, bool hex,
                         const uint8_t *raw, size_t size, iot_edge_v1_ScalarValue *value) {
    if (!point) return false;
    if (hex) {
        if (size != point->length || size > sizeof(value->value.bytes_value.bytes)) return false;
        value->kind = iot_edge_v1_ValueKind_VALUE_BYTES;
        value->which_value = iot_edge_v1_ScalarValue_bytes_value_tag;
        value->value.bytes_value.size = (pb_size_t)size;
        memcpy(value->value.bytes_value.bytes, raw, size);
        return true;
    }
    value->kind = iot_edge_v1_ValueKind_VALUE_DECIMAL;
    value->which_value = iot_edge_v1_ScalarValue_decimal_value_tag;
    return edge_meter_decode(point, raw, size, value->value.decimal_value,
                             sizeof(value->value.decimal_value));
}

static double rounded(double value, const edge_acq_scalar_format *format) {
    value *= format->scale;
    if (format->decimals >= 0 && format->decimals <= 9) {
        double factor = 1.0;
        for (int32_t i = 0; i < format->decimals; ++i) factor *= 10.0;
        value = round(value * factor) / factor;
    }
    return value;
}

bool edge_acq_scalar_decode(const edge_acq_scalar_format *format,
                            const uint8_t *raw, size_t size, iot_edge_v1_ScalarValue *value) {
    const scalar_type *type = lookup_type(format->type);
    if (!type) return false;
    if (type->kind == METER_DECIMAL || type->kind == METER_HEX)
        return decode_meter(format->industrial, type->kind == METER_HEX, raw, size, value);
    uint8_t ordered[EDGE_DEVICE_VALUE_MAX];
    if (!size || size < type->width || size > sizeof(ordered)) return false;
    if (size > 1 && strcmp(format->byte_order, "BIG_ENDIAN")) {
        memcpy(ordered, raw, size);
        reorder(ordered, size, format->byte_order);
        raw = ordered;
    }
    if (type->kind == BOOLEAN) {
        value->kind = iot_edge_v1_ValueKind_VALUE_BOOL;
        value->which_value = iot_edge_v1_ScalarValue_bool_value_tag;
        value->value.bool_value = raw[0] != 0;
        return true;
    }
    if (type->kind == TEXT) {
        value->kind = iot_edge_v1_ValueKind_VALUE_STRING;
        value->which_value = iot_edge_v1_ScalarValue_string_value_tag;
        const size_t limit = sizeof(value->value.string_value) - 1U;
        const size_t length = size < limit ? size : limit;
        memcpy(value->value.string_value, raw, length);
        value->value.string_value[length] = '\0';
        return true;
    }

    /* Bytes use the first octet. Wider numbers narrow the largest complete
     * 2/4/8-byte prefix of the configured span, even for oversized registers. */
    const size_t width = type->width;
    const size_t prefix = width == 1 ? 1 : size >= 8 ? 8 : size >= 4 ? 4 : 2;
    uint64_t bits = 0;
    for (size_t i = 0; i < prefix; ++i) bits = (bits << 8U) | raw[i];
    const bool scaled = (width == 2 || width == 4) &&
                        (format->scale != 1.0 || format->decimals >= 0);
    double number;
    if (type->kind == SIGNED_INT) {
        const int64_t n = width == 1 ? (int8_t)bits : width == 2 ? (int16_t)bits :
                          width == 4 ? (int32_t)bits : (int64_t)bits;
        if (!scaled) {
            value->kind = iot_edge_v1_ValueKind_VALUE_SIGNED;
            value->which_value = iot_edge_v1_ScalarValue_signed_value_tag;
            value->value.signed_value = n;
            return true;
        }
        number = (double)n;
    } else if (type->kind == UNSIGNED_INT) {
        const uint64_t n = width == 1 ? (uint8_t)bits : width == 2 ? (uint16_t)bits :
                           width == 4 ? (uint32_t)bits : bits;
        if (!scaled) {
            value->kind = iot_edge_v1_ValueKind_VALUE_UNSIGNED;
            value->which_value = iot_edge_v1_ScalarValue_unsigned_value_tag;
            value->value.unsigned_value = n;
            return true;
        }
        number = (double)n;
    } else if (width == 4) {
        const uint32_t word = (uint32_t)bits;
        float single;
        memcpy(&single, &word, sizeof(single));
        number = single;
    } else {
        memcpy(&number, &bits, sizeof(number));
    }
    value->kind = iot_edge_v1_ValueKind_VALUE_DOUBLE;
    value->which_value = iot_edge_v1_ScalarValue_double_value_tag;
    value->value.double_value = rounded(number, format);
    return type->kind != FLOATING || isfinite(value->value.double_value);
}

static bool encode_number(const scalar_type *type, const char *text, bool industrial,
                          uint8_t *output, size_t width) {
    char *end;
    uint64_t bits;
    errno = 0;
    if (type->kind == SIGNED_INT) {
        const int64_t value = strtoll(text, &end, 10);
        if (industrial && width < 8) {
            const int64_t limit = INT64_C(1) << (width * 8U - 1U);
            if (value < -limit || value >= limit) return false;
        }
        bits = (uint64_t)value;
    } else if (type->kind == UNSIGNED_INT) {
        if (industrial && (text[0] < '0' || text[0] > '9')) return false;
        bits = strtoull(text, &end, 10);
        if (industrial && width < 8 && bits >= (UINT64_C(1) << (width * 8U))) return false;
    } else {
        if (width != type->width) return false;
        const double value = strtod(text, &end);
        if (!isfinite(value)) return false;
        if (width == 4) {
            const float single = (float)value;
            if (!isfinite(single)) return false;
            uint32_t word;
            memcpy(&word, &single, sizeof(word));
            bits = word;
        } else {
            memcpy(&bits, &value, sizeof(bits));
        }
    }
    if (errno || end == text || *end != '\0') return false;
    while (width) {
        output[--width] = (uint8_t)bits;
        bits >>= 8U;
    }
    return true;
}

bool edge_acq_scalar_encode(const edge_acq_scalar_format *format, const char *text,
                            uint8_t *output, size_t capacity, size_t *size) {
    const scalar_type *type = lookup_type(format->type);
    if (!type) return false;
    if (type->kind == METER_DECIMAL || type->kind == METER_HEX)
        return format->industrial && edge_meter_encode(format->industrial, text, output, capacity, size);
    const size_t width = format->industrial ? edge_industrial_width(format->industrial) :
                         type->kind == BOOLEAN ? 1 : format->span;
    if (!width || width > capacity) return false;
    if (type->kind == BOOLEAN) {
        if (strcmp(text, "0") && strcmp(text, "1")) return false;
        output[0] = text[0] == '1';
    } else if (type->kind == TEXT) {
        const size_t length = strlen(text);
        if (length > width) return false;
        memcpy(output, text, length);
        memset(output + length, 0, width - length);
    } else if (!encode_number(type, text, format->industrial != NULL, output, width)) {
        return false;
    }
    if (width > 1) reorder(output, width, format->byte_order);
    *size = width;
    return true;
}
