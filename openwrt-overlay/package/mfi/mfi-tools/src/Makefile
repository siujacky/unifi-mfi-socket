# SPDX-License-Identifier: GPL-2.0-or-later
CC ?= gcc
CFLAGS ?= -Wall -Wextra -O2 -std=c99
LDFLAGS ?=

all: mfi-ctl mfid mfi-mcalite

mfi-ctl: mfi-ctl.c mfi_common.h
	$(CC) $(CFLAGS) -o $@ mfi-ctl.c $(LDFLAGS)

mfid: mfid.c mfi_common.h
	$(CC) $(CFLAGS) -o $@ mfid.c $(LDFLAGS)

mfi-mcalite: mfi-mcalite.c unifi_proto.c unifi_gcm.c unifi_proto.h unifi_gcm.h mfi_common.h
	$(CC) $(CFLAGS) -o $@ mfi-mcalite.c unifi_proto.c unifi_gcm.c $(LDFLAGS)

clean:
	rm -f mfi-ctl mfid mfi-mcalite
