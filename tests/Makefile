CORE = ../firmware/DuburiModem/am_core.c
CFLAGS = -O2 -std=c99 -Wall -Wextra -Wdouble-promotion -Wfloat-conversion

all: copies test_core test_text ../sim/libamcore.so ../sim/libamcore_notrack.so

# The Black Pill sketch carries copies of the modem files: they must stay identical.
BP = ../firmware/DuburiBlackPill
copies:
	@for f in am_core.c am_core.h am_text.c am_text.h; do \
	  cmp -s ../firmware/DuburiModem/$$f $(BP)/$$f || { echo "$(BP)/$$f differs from firmware/DuburiModem/$$f: copy it over"; exit 1; }; \
	done
.PHONY: copies

test_core: test_core.c $(CORE) ../firmware/DuburiModem/am_core.h
	$(CC) $(CFLAGS) -o $@ test_core.c $(CORE) -lm

TEXT = ../firmware/DuburiModem/am_text.c

test_text: test_text.c $(TEXT) $(CORE) ../firmware/DuburiModem/am_text.h ../firmware/DuburiModem/am_core.h
	$(CC) $(CFLAGS) -o $@ test_text.c $(TEXT) $(CORE) -lm

../sim/libamcore.so: $(CORE) ../firmware/DuburiModem/am_core.h
	$(CC) $(CFLAGS) -DAM_SIM -shared -fPIC -o $@ $(CORE) -lm

../sim/libamcore_notrack.so: $(CORE) ../firmware/DuburiModem/am_core.h
	$(CC) $(CFLAGS) -DAM_SIM -DAM_TRACK_ENABLE=0 -shared -fPIC -o $@ $(CORE) -lm

clean:
	rm -f test_core test_text ../sim/libamcore*.so
