#include <stdio.h>
#include <string.h>

#include "edge_interface.h"

static int failures;

static void expect_true(bool value, const char *message) {
    if (!value) {
        fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
}

static void expect_false(bool value, const char *message) {
    if (value) {
        fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
}

int main(void) {
    const char names[][EDGE_INTERFACE_NAME_CAPACITY] = {
        "br-lan", "eth0", "eth0.1", "eth1", "wwan0", "wwan0:1"};
    const size_t count = sizeof(names) / sizeof(names[0]);

    expect_true(edge_interface_has_subinterface("eth0", names, count),
                "VLAN parent must not be reported separately");
    expect_false(edge_interface_has_subinterface("eth0.1", names, count),
                 "VLAN interface must remain visible");
    expect_false(edge_interface_has_subinterface("br-lan", names, count),
                 "bridge must remain visible");
    expect_false(edge_interface_has_subinterface("eth1", names, count),
                 "standalone interface must remain visible");
    expect_false(edge_interface_has_subinterface("wwan0", names, count),
                 "alias syntax is not a VLAN child");
    expect_false(edge_interface_has_subinterface(NULL, names, count),
                 "null candidate must be safe");
    expect_true(edge_interface_is_managed_vpn("wg"),
                "managed VPN interface must be hidden from physical interfaces");
    expect_false(edge_interface_is_managed_vpn("wwan0"),
                 "physical interfaces must remain visible");
    expect_true(edge_interface_is_modem_device("usb0"),
                "USB modem interface must be hidden");
    expect_true(edge_interface_is_modem_device("usb0.1"),
                "USB modem subinterface must be hidden");
    expect_false(edge_interface_is_modem_device("usb1"),
                 "other USB interface must remain visible");
    expect_true(edge_interface_is_ap_device("phy0-ap0"),
                "netifd AP must be managed only by wireless configuration");
    expect_true(edge_interface_is_ap_device("phy10-ap12"), "multiple AP indices are supported");
    expect_false(edge_interface_is_ap_device("phy0-sta0"), "wireless client is not an AP");
    expect_false(edge_interface_is_ap_device("eth0.2"), "wired WAN VLAN is not an AP");
    expect_false(edge_interface_is_ap_device("phy0-ap"), "partial AP names must not match");

    if (failures != 0)
        return 1;
    puts("edge interface tests passed");
    return 0;
}
