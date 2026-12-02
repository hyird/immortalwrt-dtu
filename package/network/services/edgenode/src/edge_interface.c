#include "edge_interface.h"

#include <ctype.h>
#include <string.h>

bool edge_interface_is_managed_vpn(const char *candidate) {
    return candidate != NULL && strcmp(candidate, "wg") == 0;
}

bool edge_interface_is_modem_device(const char *candidate) {
    return candidate != NULL &&
           (strcmp(candidate, "usb0") == 0 ||
            (strncmp(candidate, "usb0.", 5U) == 0 && candidate[5] != '\0'));
}

bool edge_interface_is_ap_device(const char *candidate) {
    if (candidate == NULL || strncmp(candidate, "phy", 3U) != 0)
        return false;
    candidate += 3;
    if (!isdigit((unsigned char)*candidate))
        return false;
    do {
        ++candidate;
    } while (isdigit((unsigned char)*candidate));
    if (strncmp(candidate, "-ap", 3U) != 0)
        return false;
    candidate += 3;
    if (!isdigit((unsigned char)*candidate))
        return false;
    do {
        ++candidate;
    } while (isdigit((unsigned char)*candidate));
    return *candidate == '\0';
}

bool edge_interface_has_subinterface(
    const char *candidate,
    const char names[][EDGE_INTERFACE_NAME_CAPACITY],
    size_t count) {
    if (candidate == NULL || candidate[0] == '\0' || names == NULL)
        return false;
    const size_t length = strlen(candidate);
    if (length >= EDGE_INTERFACE_NAME_CAPACITY - 1U)
        return false;
    for (size_t index = 0; index < count; ++index)
        if (strncmp(names[index], candidate, length) == 0 &&
            names[index][length] == '.' && names[index][length + 1U] != '\0')
            return true;
    return false;
}
