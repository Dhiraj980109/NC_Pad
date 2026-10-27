# NC_PAd UART bootloader. Build with the GNU tools bundled with STM32CubeIDE;
# build.sh puts them on PATH. Output: build/ncbl.elf, build/ncbl.bin, build/ncbl.hex

TARGET  = ncbl
BUILD   = build
CC      = arm-none-eabi-gcc
OBJCOPY = arm-none-eabi-objcopy
SIZE    = arm-none-eabi-size

SRCS    = src/startup.c src/main.c
CFLAGS  = -mcpu=cortex-m4 -mthumb -mfloat-abi=soft -Os -g3 -std=gnu11 \
          -Wall -Wextra -ffunction-sections -fdata-sections \
          -DSTM32G474xx -I. \
          -I../Drivers/CMSIS/Device/ST/STM32G4xx/Include \
          -I../Drivers/CMSIS/Include
LDFLAGS = -mcpu=cortex-m4 -mthumb -mfloat-abi=soft -T bootloader.ld \
          -Wl,--gc-sections -Wl,-Map=$(BUILD)/$(TARGET).map \
          --specs=nano.specs --specs=nosys.specs -nostartfiles

OBJS    = $(SRCS:src/%.c=$(BUILD)/%.o)

all: $(BUILD)/$(TARGET).bin $(BUILD)/$(TARGET).hex
	$(SIZE) $(BUILD)/$(TARGET).elf

$(BUILD)/%.o: src/%.c ncbl_layout.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/$(TARGET).elf: $(OBJS) bootloader.ld
	$(CC) $(OBJS) $(LDFLAGS) -o $@

$(BUILD)/$(TARGET).bin: $(BUILD)/$(TARGET).elf
	$(OBJCOPY) -O binary $< $@

$(BUILD)/$(TARGET).hex: $(BUILD)/$(TARGET).elf
	$(OBJCOPY) -O ihex $< $@

$(BUILD):
	mkdir -p $(BUILD)

clean:
	rm -rf $(BUILD)

.PHONY: all clean
