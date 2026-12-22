#pragma once

/* One ordered registry. Portable configuration readers expand only metadata;
 * the acquisition worker additionally binds the execution and exchange ops. */
#define EDGE_PROTOCOLS(X) \
    X(MODBUS,      "Modbus",     "modbus",      modbus_register,  poll,    &edge_exchange_modbus, EDGE_CAP_BATCH | EDGE_CAP_KEEP_TIMEOUT) \
    X(S7,          "S7",         "s7",          s7_area,          poll,    &edge_exchange_s7,     EDGE_CAP_HANDSHAKE | EDGE_CAP_RETRY_READ | EDGE_CAP_CLIENT_ONLY) \
    X(SL651,       "SL651",      "sl651",       sl651_element,    passive, NULL,                  EDGE_CAP_QUERY | EDGE_CAP_COMMIT) \
    X(MC,          "MC",         "mc",          industrial_point, poll,    &edge_exchange_mc,     0) \
    X(FINS,        "FINS",       "fins",        industrial_point, poll,    &edge_exchange_fins,   EDGE_CAP_HANDSHAKE) \
    X(DLT645,      "DLT645",     "dlt645",      industrial_point, poll,    &edge_exchange_dlt645, 0) \
    X(EXTERNAL_IO, "ExternalIO", "external-io", external_io,      local,   NULL,                  EDGE_CAP_COMMIT)

enum {
    EDGE_CAP_BATCH = 1U,
    EDGE_CAP_HANDSHAKE = 2U,
    EDGE_CAP_QUERY = 4U,
    EDGE_CAP_COMMIT = 8U,
    EDGE_CAP_KEEP_TIMEOUT = 16U,
    EDGE_CAP_RETRY_READ = 32U,
    EDGE_CAP_POLL = 64U,
    EDGE_CAP_PASSIVE = 128U,
    EDGE_CAP_LOCAL = 256U,
    EDGE_CAP_WRITE = 512U,
    EDGE_CAP_READBACK = 1024U,
    EDGE_CAP_CLIENT_ONLY = 2048U,
};

#define EDGE_MODEL_poll (EDGE_CAP_POLL | EDGE_CAP_WRITE | EDGE_CAP_READBACK)
#define EDGE_MODEL_passive EDGE_CAP_PASSIVE
#define EDGE_MODEL_local (EDGE_CAP_LOCAL | EDGE_CAP_WRITE | EDGE_CAP_READBACK)
