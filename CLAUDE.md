# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project Overview

This is an ESP32-C3 based Maker Chip Gacha machine firmware built with ESP-IDF v5.4. The device recognizes coins (100/500 yen), accepts payment, and dispenses maker chips when the purchase button is pressed. It includes Wi-Fi configuration, NTP time sync, purchase logging, and LCD display functionality.

## Common Development Commands

### Building and Flashing
```bash
# Build the project
idf.py build

# Flash to ESP32-C3 (default port COM3)
idf.py -p COM3 flash

# Monitor serial output
idf.py -p COM3 monitor

# Flash and monitor in one command
idf.py -p COM3 flash monitor

# Clean build files
idf.py clean

# Open configuration menu
idf.py menuconfig
```

### Port Configuration
The default serial port is set to COM3 in VSCode tasks. Adjust the port in `.vscode/tasks.json` if your ESP32-C3 is on a different port.

## Code Architecture

### Core Components

**Main Application (`main/main.c`)**
- Initializes all hardware components and starts FreeRTOS tasks
- Manages coin detection interrupt handling and pulse counting
- Coordinates between LCD display, servo motor, and logging subsystems

**Hardware Abstraction (`main/common.h`)**
- Centralized GPIO definitions for ESP32-C3 Mini and Super Mini variants
- Hardware-specific constants (debounce times, pulse thresholds)
- Type definitions for coin types and data structures
- Function prototypes for all major subsystems

**Key Subsystems:**
- **LCD Display (`lcd_ips.c/h`)**: SPI-based LCD control with state management
- **Wi-Fi Configuration (`wifi_config.c/h`)**: SoftAP setup and STA connection with NTP sync
- **Web Interface (`web_config.c/h`)**: HTTP server for Wi-Fi setup and purchase log viewing
- **Motor Control (`ledc_cont.c`)**: PWM-based servo motor control for chip dispensing

### FreeRTOS Task Structure

The firmware uses a multi-task architecture:
- **Coin Selector Task**: Processes coin detection events from interrupt queue
- **LCD Update Task**: Handles display state changes via message queue  
- **Wi-Fi Setup Task**: Manages network connectivity and NTP synchronization
- **NTP Update Task**: Periodic time synchronization

### Data Storage (NVS)

**Wi-Fi Configuration:**
- Namespace: `wifi_cfg`
- Keys: `wifi_ssid`, `wifi_pass`

**Purchase Logging:**
- Namespace: `chip_buy_log` 
- Keys: `buy_log` (log entries), `buy_count` (purchase counter)
- Maximum 1000 log entries with UNIX timestamps

### Hardware Configuration

**GPIO Pin Assignments (ESP32-C3 Mini):**
- GPIO3: Coin selector pulse input
- GPIO1: External LED (active low)
- GPIO10: External purchase button
- GPIO0: Servo motor PWM output
- GPIO2: Force chip eject button
- GPIO9: Onboard BOOT button (log operations)
- GPIO18/19: LCD SPI (MOSI/SCLK)
- GPIO4-7: LCD control signals (RST/DC/CS/BLK)

**Coin Detection Logic:**
- 100 yen coin = 1 pulse
- 500 yen coin = 5 pulses
- Pulse validation with debouncing and quality checks
- Configurable timing thresholds in `common.h`

## Development Guidelines

### Code Style
- Follow ESP-IDF coding conventions
- Use clear English or romanized Japanese for identifiers
- Japanese comments and log messages are acceptable
- GPIO definitions use descriptive macro names
- Minimize ISR handler processing - use queues for main task delegation

### Hardware Considerations
- ESP32-C3 RISC-V architecture specific optimizations
- Power consumption awareness for coin-operated device
- Proper debouncing for mechanical coin selector inputs
- SPI LCD requires careful timing coordination with FreeRTOS

### Multi-tasking Best Practices
- Use FreeRTOS queues and semaphores for task communication
- Implement proper task priorities to ensure coin detection reliability
- Protect shared resources (NVS, LCD) with mutexes
- Avoid blocking operations in ISR contexts

### Testing and Debugging
- Serial monitor output provides detailed pulse statistics and system state
- BOOT button operations: short press (log display), 5s hold (log clear), 10s hold (NVS reset)
- Web interface accessible at 192.168.4.1 when in SoftAP mode
- Purchase logs viewable via both serial output and web interface

## Hardware Variants
The codebase supports both ESP32-C3 Mini and Super Mini variants via conditional compilation in `common.h`. The Mini variant is currently active (controlled by `#if 1` preprocessor directive).