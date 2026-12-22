#include "edge_config.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <uci.h>
#include <unistd.h>
#include "edge_capability.h"

#include "edge_protocol.h"
#include "edge_url.h"
#include "edge_util.h"

static bool copy_option(struct uci_context *context, struct uci_section *section,
                        const char *name, char *output, size_t capacity,
                        bool required, char *error, size_t error_size) {
    const char *value = uci_lookup_option_string(context, section, name);
    if (value == NULL || value[0] == '\0') {
        if (required) {
            char message[128];
            snprintf(message, sizeof(message), "missing UCI option: %s", name);
            edge_set_error(error, error_size, message);
            return false;
        }
        /* Preserve caller defaults for optional values. Zero-initialized outputs stay empty. */
        return true;
    }
    if (strlen(value) >= capacity) {
        char message[128];
        snprintf(message, sizeof(message), "UCI option too long: %s", name);
        edge_set_error(error, error_size, message);
        return false;
    }
    memcpy(output, value, strlen(value) + 1U);
    return true;
}

static bool bool_option(struct uci_context *context, struct uci_section *section,
                        const char *name, bool fallback) {
    const char *value = uci_lookup_option_string(context, section, name);
    if (value == NULL)
        return fallback;
    return strcmp(value, "1") == 0 || strcmp(value, "true") == 0 ||
           strcmp(value, "yes") == 0 || strcmp(value, "on") == 0;
}

static unsigned long number_option(struct uci_context *context, struct uci_section *section,
                                   const char *name, unsigned long fallback,
                                   unsigned long minimum, unsigned long maximum) {
    const char *value = uci_lookup_option_string(context, section, name);
    if (value == NULL || value[0] == '\0')
        return fallback;
    errno = 0;
    char *end = NULL;
    const unsigned long parsed = strtoul(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0' || parsed < minimum || parsed > maximum)
        return fallback;
    return parsed;
}

/* Runs inside the supervised config reader, never before procd registration.
 * A configured model is an explicit override. Cache first-boot detection in
 * UCI for other consumers, but do not require writable flash to identify it. */
static bool load_model(struct uci_context *context, struct uci_package **package,
                       struct uci_section *node, edge_app_config *config) {
    if (config->model[0]) return true;
    FILE *input = fopen("/tmp/sysinfo/model", "r");
    if (!input) return false;
    char detected[sizeof(config->model) + 1U];
    const bool read = fgets(detected, sizeof(detected), input) != NULL;
    fclose(input);
    if (!read) return false;
    const size_t n = strcspn(detected, "\r\n");
    if (!n || n >= sizeof(config->model)) return false;
    memcpy(config->model, detected, n);
    config->model[n] = '\0';
    struct uci_ptr ptr = {.p = *package, .s = node, .option = "model", .value = config->model};
    if (uci_set(context, &ptr) == UCI_OK)
        (void)uci_commit(context, package, false);
    return true;
}

static bool duplicate_platform(const edge_app_config *config, const uint8_t id[16]) {
    for (size_t index = 0; index < config->platform_count; ++index)
        if (memcmp(config->platforms[index].id, id, 16U) == 0)
            return true;
    return false;
}

bool edge_config_load(edge_app_config *config, char *error, size_t error_size) {
    if (config == NULL) {
        edge_set_error(error, error_size, "config output is null");
        return false;
    }
    memset(config, 0, sizeof(*config));
    config->heartbeat_interval_sec = 300U;
    uint8_t bootstrap_id[16];
    if (!edge_parse_uuid_bytes(EDGE_BOOTSTRAP_PLATFORM_ID, bootstrap_id)) {
        edge_set_error(error, error_size, "invalid default platform id");
        return false;
    }

    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    if (context == NULL || uci_load(context, "edgenode", &package) != UCI_OK) {
        if (context != NULL)
            uci_free_context(context);
        edge_set_error(error, error_size, "cannot load /etc/config/edgenode");
        return false;
    }

    struct uci_section *node = NULL;
    bool have_hardware = false;
    bool have_modem = false;
    struct uci_element *element;
    uci_foreach_element(&package->sections, element) {
        struct uci_section *section = uci_to_section(element);
        if (strcmp(section->type, "node") == 0) {
            if (node ||
                !copy_option(context, section, "imei", config->imei, sizeof(config->imei),
                             false, error, error_size) ||
                !copy_option(context, section, "model", config->model, sizeof(config->model),
                             false, error, error_size))
                goto fail;
            if (config->imei[0] != '\0' && !edge_protocol_validate_imei(config->imei)) {
                edge_set_error(error, error_size, "node IMEI must be 15 digits with valid Luhn check");
                goto fail;
            }
            config->gateway.enabled = bool_option(context, section, "modbus_gateway", false);
            config->gateway.port = (uint16_t)number_option(context, section, "modbus_gateway_port", 502U, 1U, 65535U);
            const char *unit = uci_lookup_option_string(context, section, "modbus_gateway_unit_id");
            const unsigned long unit_id = number_option(context, section, "modbus_gateway_unit_id", 0U, 1U, 247U);
            if (unit != NULL && unit[0] != '\0' && unit_id == 0U) {
                edge_set_error(error, error_size, "modbus_gateway_unit_id must be between 1 and 247");
                goto fail;
            }
            config->gateway.unit_id = unit_id ? (uint8_t)unit_id : 1U;
            if (!copy_option(context, section, "modbus_gateway_interface", config->gateway.interface_name,
                             sizeof(config->gateway.interface_name), false, error, error_size))
                goto fail;
            config->heartbeat_interval_sec = (uint16_t)number_option(
                context, section, "heartbeat_interval_sec", 300U, 5U, 3600U);
            node = section;
            continue;
        }
        if (strcmp(section->type, "hardware") == 0) {
            if (have_hardware ||
                !copy_option(context, section, "serial_port", config->serial_port,
                             sizeof(config->serial_port), true, error, error_size) ||
                !copy_option(context, section, "lan_interface", config->lan_interface,
                             sizeof(config->lan_interface), true, error, error_size) ||
                !copy_option(context, section, "wan_interface", config->wan_interface,
                             sizeof(config->wan_interface), true, error, error_size))
                goto fail;
            config->bridge = bool_option(context, section, "bridge", false);
            config->serial_rs485 = bool_option(context, section, "serial_rs485", false);
            have_hardware = true;
            continue;
        }
        if (strcmp(section->type, "modem") == 0) {
            if (have_modem ||
                !copy_option(context, section, "at_port", config->modem_at_port,
                             sizeof(config->modem_at_port), true, error, error_size) ||
                !copy_option(context, section, "status_path", config->modem_status_path,
                             sizeof(config->modem_status_path), true, error, error_size))
                goto fail;
            have_modem = true;
            continue;
        }
        if (strcmp(section->type, "platform") != 0 ||
            !bool_option(context, section, "enabled", true))
            continue;
        if (config->platform_count >= EDGE_MAX_PLATFORMS) {
            edge_set_error(error, error_size, "too many enabled platform sections");
            goto fail;
        }
        char id[37];
        uint8_t parsed_id[16];
        if (!copy_option(context, section, "id", id, sizeof(id), true, error, error_size) ||
            !edge_parse_uuid_bytes(id, parsed_id)) {
            edge_set_error(error, error_size, "platform id must be a UUID");
            goto fail;
        }
        edge_platform_config *platform = &config->platforms[config->platform_count];
        memcpy(platform->id, parsed_id, sizeof(platform->id));
        if (!copy_option(context, section, "url", platform->url, sizeof(platform->url),
                         true, error, error_size))
            goto fail;
        if (duplicate_platform(config, platform->id)) {
            edge_set_error(error, error_size, "platform id must be unique");
            goto fail;
        }
        if (!edge_url_valid_platform_base(platform->url)) {
            edge_set_error(error, error_size,
                      "platform url must be an http or https base URL without a path");
            goto fail;
        }
        snprintf(platform->name, sizeof(platform->name), "%s", section->e.name);
        if (!copy_option(context, section, "name", platform->name,
                         sizeof(platform->name), false, error, error_size))
            goto fail;
        platform->enabled = true;
        platform->bootstrap =
            memcmp(platform->id, bootstrap_id, sizeof(bootstrap_id)) == 0;
        platform->priority = (uint16_t)number_option(context, section, "priority", 100U, 0U, 65535U);
        platform->reconnect_interval_sec = (uint16_t)number_option(
            context, section, "reconnect_interval_sec", 5U, 1U, 3600U);
        platform->outbox_max_bytes = (uint32_t)number_option(
            context, section, "outbox_max_bytes", 256U * 1024U,
            16U * 1024U, 8U * 1024U * 1024U);
        ++config->platform_count;
    }

    if (!node) {
        edge_set_error(error, error_size, "one node section is required");
        goto fail;
    }
    if (!load_model(context, &package, node, config)) {
        edge_set_error(error, error_size, "missing UCI option: model");
        goto fail;
    }
    config->terminal_available = edge_capability_has_terminal();
    config->external_io_available = access("/etc/init.d/dtu-io", X_OK) == 0;
    uci_unload(context, package);
    uci_free_context(context);
    return true;

fail:
    uci_unload(context, package);
    uci_free_context(context);
    return false;
}

bool edge_config_save_modbus_gateway(const edge_gateway_config *config) {
    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    if (!context) return false;
    bool ok = uci_load(context, "edgenode", &package) == UCI_OK;
    struct uci_section *node = NULL;
    if (ok) {
        struct uci_element *element;
        uci_foreach_element(&package->sections, element) {
            struct uci_section *section = uci_to_section(element);
            if (!strcmp(section->type, "node")) { node = section; break; }
        }
    }
    char port[6], unit[4];
    snprintf(port, sizeof(port), "%u", config->port);
    snprintf(unit, sizeof(unit), "%u", config->unit_id);
    const char *names[] = {"modbus_gateway", "modbus_gateway_port", "modbus_gateway_interface", "modbus_gateway_unit_id"};
    const char *values[] = {config->enabled ? "1" : "0", port, config->interface_name, unit};
    ok = ok && node && config->unit_id >= 1U && config->unit_id <= 247U;
    for (size_t i = 0; ok && i < sizeof(names) / sizeof(names[0]); ++i) {
        struct uci_ptr ptr = {.p = package, .s = node, .option = names[i], .value = values[i]};
        ok = uci_set(context, &ptr) == UCI_OK;
    }
    if (ok) ok = uci_commit(context, &package, false) == UCI_OK;
    if (package) uci_unload(context, package);
    uci_free_context(context);
    return ok;
}
