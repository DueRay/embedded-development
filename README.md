# Embedded Development

This repository exists for education purposes. I use it to learn embedded development and to keep my practice projects in one place.

## Task 4.7: SWD debug

This task blinks an LED at a fixed interval. A button press selects the next blink period. The program uses the ST-Link SWD interface to download and debug the firmware.

The blink logic does not use the HAL. It writes and reads the GPIO registers directly:

- `GPIOC->BSRR` sets or resets PC14 (the LED).
- `GPIOC->ODR` gives the current LED state.
- `GPIOA->IDR` gives the button state on PA0.

STM32CubeMX generates the clock and GPIO initialization code with the HAL. The task permits the HAL for initialization.

The project uses STM32CubeMX 6.18.1, the HAL library (STM32Cube FW_F4 V1.28.3), CMake, and an STM32F411CEU6 board (Black Pill).

### Circuit

The circuit comes from the lesson project in Cirkit Designer.

<img src="home-task-4-7-circuit.png" alt="Black Pill with an LED and a 200 Ω resistor on PC14" width="380">

### Parts

- STM32F411CEU6 board (Black Pill)
- ST-Link V2 programmer
- Red LED
- 200 Ω resistor
- KEY button on the board (PA0)

### Wiring

| Device pin | STM32F411 |
|---|---|
| Resistor end 1 | C14 (PC14) |
| Resistor end 2 | LED anode (+, long leg) |
| LED cathode (−, short leg) | G (GND) |
| KEY button | PA0, on the board |
| ST-Link SWDIO | DIO (PA13) |
| ST-Link SWCLK | SCK (PA14) |
| ST-Link GND | GND |
| ST-Link 3.3V | 3V3 |

The LED is active high. A 1 on PC14 turns the LED on.

The KEY button connects PA0 to GND. The internal pull-up resistor keeps PA0 at 1 when you release the button. Thus, a 0 on PA0 means "pressed".

**Note:** The STM32F411 datasheet limits the current of PC13, PC14 and PC15 to 3 mA. With a 200 Ω resistor and a red LED, the current is approximately 7 mA. For a long test, use a resistor of 470 Ω or more.

### Blink periods

| Button presses | Half period | LED on and off |
|---|---|---|
| 0 (start) | 500 ms | 1 Hz |
| 1 | 1000 ms | 0.5 Hz |
| 2 | 2000 ms | 0.25 Hz |
| 3 | 100 ms | 5 Hz |
| 4 | 250 ms | 2 Hz |
| 5 | 500 ms | 1 Hz, the list starts again |

### Registers

| Register | Address | Bit | Use |
|---|---|---|---|
| `GPIOC->ODR` | `0x40020814` | 14 (`GPIO_ODR_OD14`) | Read the LED state |
| `GPIOC->BSRR` | `0x40020818` | 14 (`GPIO_BSRR_BS14`) | Turn the LED on |
| `GPIOC->BSRR` | `0x40020818` | 30 (`GPIO_BSRR_BR14`) | Turn the LED off |
| `GPIOA->IDR` | `0x40020010` | 0 (`GPIO_IDR_ID0`) | Read the button |

The program writes to `BSRR` and not to `ODR`. One write to `BSRR` changes only one pin. An interrupt cannot corrupt the other pins of port C.

### How the program works

1. The SysTick interrupt increments `ms_ticks` each 1 ms (`stm32f4xx_it.c`).
2. The main loop compares `ms_ticks` with the time of the last LED toggle. When `period_ms` is over, `led_toggle()` changes the LED state.
3. Each 20 ms, `btn_is_pressed()` reads PA0. The 20 ms interval removes the contact bounce of the button.
4. When the state changes from "released" to "pressed", the program increments `press_cnt` and selects the next value from `periods[]`.

The program does not use `HAL_Delay()`. Thus, the LED and the button work at the same time.

### STM32CubeMX settings

| Peripheral | Setting | Value |
|---|---|---|
| SYS | Debug | Serial Wire (PA13 SWDIO, PA14 SWCLK) |
| SYS | Timebase source | SysTick |
| RCC | Clock source | HSE 25 MHz, PLL to 100 MHz |
| GPIO | PC14 | Output push-pull, no pull, low speed, label `LED` |
| GPIO | PA0 | Input, pull-up, label `BTN` |

If you set "Debug" to "No Debug", the program can use PA13 and PA14 as GPIO. Then the ST-Link cannot connect while the program runs. To connect again, hold the NRST button and connect the ST-Link under reset.

### SWD debug in CLion

The CMake `Debug` preset compiles with `-O0 -g3`. Thus, the debugger shows all the variables and lines.

Make a debug configuration:

1. Select **Run | Edit Configurations**.
2. Add an **Embedded GDB Server** configuration.
3. Set **Target** and **Executable binary** to `stm-practice`.
4. Set **Debugger** to `C:\ST\STM32CubeCLT_1.22.0\GNU-tools-for-STM32\bin\arm-none-eabi-gdb.exe`.
5. Set **Download executable** to **Always**.
6. Set **'target remote' args** to `localhost:61234`.
7. Set **GDB Server** to `C:\ST\STM32CubeCLT_1.22.0\STLink-gdb-server\bin\ST-LINK_gdbserver.exe`.
8. Set **GDB Server args** to `-p 61234 -d -cp C:\ST\STM32CubeCLT_1.22.0\STM32CubeProgrammer\bin`. The `-d` option selects SWD mode.

Load the register descriptions:

1. Start the debug session.
2. In the **Peripherals** tab of the debug window, click **Load .svd file**.
3. Select `C:\ST\STM32CubeCLT_1.22.0\STMicroelectronics_CMSIS_SVD\STM32F411.svd`.
4. Select the GPIOA and GPIOC peripherals.

Do these steps to examine the program:

1. Put a breakpoint on the line `press_cnt++;`.
2. Push the KEY button. The program stops at the breakpoint.
3. Add `press_cnt`, `idx` and `period_ms` to **Watches**.
4. Step over the line `period_ms = periods[idx];`. The value of `period_ms` changes.
5. Open **GPIOA > IDR**. While you hold the button, bit `IDR0` is 0.
6. Put a breakpoint in `led_toggle()`. Step over the `BSRR` write. Bit `ODR14` in **GPIOC > ODR** changes, and the LED changes.
7. Remove the breakpoints. Right-click `period_ms` and select **Set Value**. Type `50` and continue. The LED blinks faster.

### SWD check on the board

I wrote the firmware with STM32CubeProgrammer over SWD. Then I read the RAM and the GPIO registers while the program ran (`STM32_Programmer_CLI -c port=SWD mode=HOTPLUG -r32 <address> <size>`). The hot-plug mode reads the memory and does not stop the core.

| Variable or register | Address | Sample 1 | Sample 2 | Sample 3 |
|---|---|---|---|---|
| `idx` | `0x2000000C` | 2 | 2 | 2 |
| `period_ms` | `0x20000010` | 500 | 500 | 500 |
| `ms_ticks` | `0x20000034` | 3442 | 4890 | 6286 |
| `press_cnt` | `0x20000038` | 0 | 0 | 0 |
| `blink_cnt` | `0x2000003C` | 6 | 9 | 12 |
| `GPIOC->ODR` | `0x40020814` | `0x4000` | `0x4000` | `0x0000` |
| `GPIOA->IDR` | `0x40020010` | `0xC03F` | `0xC03F` | `0xC03F` |

- `ms_ticks` increased by approximately 1450 between the samples. The SysTick counter works.
- `blink_cnt` increased by 3 in each interval of approximately 1450 ms. Thus, the LED toggles each 500 ms.
- Bit 14 of `GPIOC->ODR` changes between 1 and 0. The LED turns on and off.
- Bit 0 of `GPIOA->IDR` is 1. The pull-up keeps PA0 high while the button is released.

### Changes from the lesson code

The lesson code uses HAL functions in the main loop. The task requires register access for the blink logic. Thus, this project replaces each HAL call with the register operation that the HAL function does internally:

| Lesson code (HAL) | This project (registers) |
|---|---|
| `HAL_GPIO_TogglePin(GPIOC, GPIO_PIN_14)` | `led_toggle()`: reads `GPIOC->ODR`, writes `GPIO_BSRR_BS14` or `GPIO_BSRR_BR14` to `GPIOC->BSRR` |
| `HAL_GPIO_ReadPin(GPIOA, GPIO_PIN_0) == GPIO_PIN_RESET` | `btn_is_pressed()`: `(GPIOA->IDR & GPIO_IDR_ID0) == 0U` |
| `HAL_GetTick()` | `ms_ticks`, incremented in `SysTick_Handler()` |

The algorithm is the same as in the lesson: the 20 ms button scan, the edge detection, and the list of periods. The initialization code (`HAL_Init()`, `SystemClock_Config()`, `MX_GPIO_Init()`) still uses the HAL, because STM32CubeMX generates it.

Other changes:

- In the lesson code, `period_ms` starts at 0. The LED then toggles in each pass of the loop until the first button press. In this project, `period_ms` starts at 500 ms.
- The variables for the debugger are `volatile` and global. Thus, the compiler keeps them at a high optimization level too.
- This project removes the unused variable `lastprev_state`.
- PC14 has the label `LED` in STM32CubeMX. The code uses `LED_Pin` and `BTN_Pin` in `MX_GPIO_Init()`.
- The lesson code uses the HSI at 16 MHz. This project keeps the HSE and PLL at 100 MHz from the earlier tasks. The blink time does not change. `HAL_RCC_ClockConfig()` sets SysTick to 1 ms at each clock frequency.
- `Error_Handler()` turns on the LED. Thus, an error shows as an LED that is always on.

### Build and run

1. Open the project folder in CLion and select the `Debug` CMake preset.
2. Build the project.
3. Connect the ST-Link to the SWD pins of the board.
4. Start the **Embedded GDB Server** configuration with **Debug** or **Run**.
5. The LED blinks at 1 Hz. Push the KEY button to select the next period.
