XRDPSRC ?= vendor
MODDIR ?= /usr/lib/x86_64-linux-gnu/xrdp
CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -fPIC
CPPFLAGS += -I. -I$(XRDPSRC)/common -I$(XRDPSRC)/xup
LDFLAGS += -shared
LDLIBS += -ldl

TARGET = libxup_vmconnect.so

all: $(TARGET)

$(TARGET): libxup_vmconnect.c config_ac.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ libxup_vmconnect.c $(LDLIBS)

install: $(TARGET)
	install -d $(MODDIR)
	install -m 0755 $(TARGET) $(MODDIR)/

tests/mock_libxup.so: tests/mock_libxup.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $<

tests/test_hook: tests/test_hook.c $(TARGET)
	$(CC) $(CPPFLAGS) $(CFLAGS) -rdynamic -o $@ $< -ldl

test: $(TARGET) tests/mock_libxup.so tests/test_hook
	./tests/test_hook

clean:
	rm -f $(TARGET) tests/mock_libxup.so tests/test_hook

.PHONY: all install test clean
