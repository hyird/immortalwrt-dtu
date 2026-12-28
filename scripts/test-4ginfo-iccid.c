// SPDX-License-Identifier: Apache-2.0
/* cc -std=gnu11 -Wall -Wextra -Werror scripts/test-4ginfo-iccid.c -luci -o /tmp/test-iccid */
#define main modemctl_main
#include "../package/luci-app-4ginfo/src/modemctl.c"
#undef main
#include <assert.h>

static void check(const char *response, const char *expected)
{
	struct at_result result = { .ok = true };
	char line[128] = "";
	FILE *status = fmemopen(line, sizeof(line), "w");

	assert(status && strlen(response) < sizeof(result.response));
	strcpy(result.response, response);
	assert(parse_probe_result(status, "iccid", &result) == (expected != NULL));
	assert(fclose(status) == 0);
	if (expected == NULL) {
		/* The next AT variant may succeed. Do not expose the rejected reply. */
		assert(line[0] == '\0');
	} else {
		assert(strcmp(line, expected) == 0);
	}
}

int main(void)
{
	check("AT+ICCID\r\r\n+ICCID: 898600123456D8901234\r\nOK\r\n",
		"iccid=898600123456D8901234\n");
	check("AT+QCCID\r\n+QCCID: 89860012345678901234\r\nOK\r\n",
		"iccid=89860012345678901234\n");
	check("+QCCID: 8986001234567890123F\r\n", "iccid=8986001234567890123F\n");
	check("+OTHER: 89860012345678901234\r\n+CCID: \"898600123456d890123456\" \r\n",
		"iccid=898600123456d890123456\n");
	check("\t898600123456789012\nOK\n", "iccid=898600123456789012\n");
	check("+ICCID: 89860012345678901\r\nOK\r\n", NULL);
	check("+ICCID: 89860012345678901234567\r\nOK\r\n", NULL);
	check("+ICCID: 8986001234567890123Z\r\nOK\r\n", NULL);
	check("+CCID: \"89860012345678901234\r\nOK\r\n", NULL);
	check("AT+ICCID\r\nOK\r\n", NULL);
	puts("PASS ICCID status: IT692, IT694, quoted, bare, bounds and malformed replies");
}
