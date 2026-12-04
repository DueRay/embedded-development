# Embedded Development

This repository exists for education purposes. I use it to learn embedded development and to keep my practice projects in one place.

## Task 4.7: SWD debug

An LED on PC14 blinks at equal intervals. Each press of the KEY button (PA0) selects the next blink period: 100, 250, 500, 1000 or 2000 ms. The board is an STM32F411CEU6 (Black Pill). The blink logic uses direct register access and does not use the HAL. I examined the program with the CLion debugger through the ST-Link SWD interface.

### Changes from the lesson code

| Lesson code (HAL) | This project (registers) |
|---|---|
| `HAL_GPIO_TogglePin(GPIOC, GPIO_PIN_14)` | `led_toggle()`: reads `GPIOC->ODR`, writes `GPIO_BSRR_BS14` or `GPIO_BSRR_BR14` to `GPIOC->BSRR` |
| `HAL_GPIO_ReadPin(GPIOA, GPIO_PIN_0) == GPIO_PIN_RESET` | `btn_is_pressed()`: `(GPIOA->IDR & GPIO_IDR_ID0) == 0U` |
| `HAL_GetTick()` | `ms_ticks`, a counter that `SysTick_Handler()` increments each 1 ms |

Other changes:

- In the lesson code, `period_ms` starts at 0. The LED then toggles in each pass of the loop until the first button press. In this project, `period_ms` starts at 500 ms.
- The variables for the debugger are `volatile` and global. The new `blink_cnt` variable counts the LED toggles.
- This project removes the unused variable `lastprev_state`.
- PC14 has the label `LED` and PA0 has the label `BTN` in STM32CubeMX.
- The lesson code uses the HSI at 16 MHz. This project keeps the HSE and PLL at 100 MHz from the earlier tasks. The blink time does not change, because SysTick gives 1 ms at each clock frequency.
- `Error_Handler()` turns on the LED through `BSRR`.

### Debugger

The screenshot shows the variables after one button press. `press_cnt` is 1, `idx` changed from 2 to 3, and `period_ms` changed from 500 to 1000 ms.

<img src="home-task-4-7.png" alt="Variables in the CLion debugger after one button press" width="282">
