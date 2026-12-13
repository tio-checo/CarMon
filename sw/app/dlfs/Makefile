CC= cc

# build directory
BUILD_DIR= build.macos

# project directories containing header files
HEADER_DIRS= -I./

# build for the compiler's native architecture
CFLAGS= -Wall $(HEADER_DIRS)
LDFLAGS=

OBJDUMP= $(BUILD_DIR)/dump.o
OBJFORMAT= $(BUILD_DIR)/format.o

APPDUMP= dlfsdump
APPFORMAT= dlfsformat

.PHONY: all clean $(APPDUMP) $(APPFORMAT)

# format.c still requires its platform-specific port.
all: $(BUILD_DIR)/$(APPDUMP)

$(BUILD_DIR):
	mkdir -p $@

$(APPDUMP): $(BUILD_DIR)/$(APPDUMP)

$(BUILD_DIR)/$(APPDUMP): $(OBJDUMP)
	$(CC) $(LDFLAGS) -o $@ $(OBJDUMP)

$(OBJDUMP): dump.c dlfs.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c -o $@ $<

$(APPFORMAT): $(BUILD_DIR)/$(APPFORMAT)

$(BUILD_DIR)/$(APPFORMAT): $(OBJFORMAT)
	$(CC) $(LDFLAGS) -o $@ $(OBJFORMAT)

$(OBJFORMAT): format.c dlfs.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	$(RM) $(OBJDUMP) $(OBJFORMAT) \
	    $(BUILD_DIR)/$(APPDUMP) $(BUILD_DIR)/$(APPFORMAT)
