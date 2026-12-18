/* Prints the inform JSON for UP6 and USPPDUP, and parses controller replies. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "unifi_proto.h"
static void show(const char *model, bool overrides)
{
	static char buf[16384]; size_t n = 0; int i;
	struct unifi_inform_state st; memset(&st, 0, sizeof(st));
	snprintf(st.model, sizeof(st.model), "%s", model);
	st.report_overrides = overrides; st.num_outlets = 8; st.outlet_enabled = true;
	for (i = 0; i < 8; i++) {
		st.outlets[i].index = i + 1; st.outlets[i].has_relay = st.outlets[i].has_metering = true;
		st.outlets[i].relay_state = i & 1; st.outlets[i].voltage = 120.5; st.outlets[i].power = i;
	}
	if (unifi_build_inform_json(&st, buf, sizeof(buf), &n)) exit(1);
	printf("%s\n", buf);
}
int main(void)
{
	show("UP6", false); show("USPPDUP", true);
	return 0;
}
