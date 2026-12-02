# Embedded Development

This repository exists for education purposes. I use it to learn embedded development and to keep my practice projects in one place.

## Task 4.6: ADC and UART with DMA

This task reads a potentiometer with the ADC and sends the values to a serial console. Two DMA streams move the data:

1. DMA2 copies each ADC result into a buffer in RAM.
2. DMA1 copies a text line from RAM to the UART.

The CPU does not copy ADC samples or UART bytes. It only calculates the average value and writes the text line.

The project uses STM32CubeMX 6.18.1, the HAL library (STM32Cube FW_F4 V1.28.3), CMake, and an STM32F411CEU6 board (Black Pill).

### Console output

The screenshot shows the CLion serial monitor on COM4 at 115200 baud. The values go up while the potentiometer turns.

<img src="home-task-4-6.png" alt="ADC values from the potentiometer in the CLion serial monitor" width="480">

### Parts

- STM32F411CEU6 board (Black Pill)
- ST-Link V2 programmer
- 10 kΩ potentiometer
- USB to TTL adapter with a CH340 chip

### Wiring

| Device pin | STM32F411 |
|---|---|
| Potentiometer end 1 | 3V3 |
| Potentiometer wiper (middle pin) | PA1 (ADC1_IN1) |
| Potentiometer end 2 | GND |
| USB to TTL RXD | PA2 (USART2_TX) |
| USB to TTL TXD | PA3 (USART2_RX), optional |
| USB to TTL GND | GND |
| ST-Link SWDIO | DIO (PA13) |
| ST-Link SWCLK | SCK (PA14) |
| ST-Link GND | GND |
| ST-Link 3.3V | 3V3 |

The ST-Link supplies power to the board. Do not connect the power pin of the USB to TTL adapter. All the GND pins must connect together.

The lesson code uses PA0 for the ADC. On the Black Pill, the KEY button connects PA0 to GND. A press of the button shorts the potentiometer wiper to GND. Thus, this project uses PA1.

### Data path

```
PA1 → ADC1 → DMA2 Stream0 → adc_buf[16] → CPU → tx_buf → DMA1 Stream6 → USART2 → PA2 → USB to TTL → PC
```

| Step | Who does the work | Work |
|---|---|---|
| 1 | ADC1 | Converts the voltage on PA1 continuously, approximately 50,000 times each second. |
| 2 | DMA2 Stream0 | Copies each result into `adc_buf`. At the end of the buffer, it starts again at the first item (circular mode). |
| 3 | CPU | Each 200 ms, calculates the average of the 16 values and the voltage in millivolts. |
| 4 | CPU | Writes the text line into `tx_buf` with `snprintf()` and calls `HAL_UART_Transmit_DMA()` one time. |
| 5 | DMA1 Stream6 | Copies the bytes from `tx_buf` to the USART2 data register, one byte when the UART is ready. |
| 6 | CPU (interrupt) | After the last byte, `HAL_UART_TxCpltCallback()` sets `uart_busy` to 0. |

The `uart_busy` flag prevents a change to `tx_buf` while DMA reads it. The main loop writes a new line only when the flag is 0.

The output format is:

```
ADC: 2048 | 1650 mV
```

The voltage is `raw * 3300 / 4095`. The program uses only integer calculations.

### STM32CubeMX settings

| Peripheral | Setting | Value |
|---|---|---|
| RCC | Clock source | HSE 25 MHz, PLL to 100 MHz (APB1 50 MHz, APB2 100 MHz) |
| ADC1 | Channel | IN1 (PA1) |
| | Resolution | 12 bit |
| | Clock | PCLK2 / 4 = 25 MHz |
| | Sample time | 480 cycles |
| | Continuous conversion | Enabled |
| | DMA continuous requests | Enabled |
| ADC1 DMA | Stream | DMA2 Stream0, channel 0 |
| | Direction | Peripheral to memory |
| | Mode | Circular |
| | Data width | Half word (16 bit) |
| USART2 | Mode | Asynchronous, 115200 baud, 8N1 |
| USART2_TX DMA | Stream | DMA1 Stream6, channel 4 |
| | Direction | Memory to peripheral |
| | Mode | Normal |
| | Data width | Byte |
| NVIC | Interrupts | DMA2 Stream0, DMA1 Stream6, USART2 global |
| GPIO | PC13 | Output, onboard LED |

The USART2 global interrupt is necessary. The HAL calls `HAL_UART_TxCpltCallback()` from the USART2 interrupt, not from the DMA interrupt. Without this interrupt, `uart_busy` stays at 1 and the output stops after the first line.

The lesson code uses a sample time of 84 cycles. One conversion then takes 96 ADC clock cycles, so the ADC makes approximately 260,000 samples each second. The DMA gives 2 interrupts for each pass through the 16-item buffer, so the CPU gets approximately 33,000 interrupts each second. With 480 cycles, the ADC makes approximately 50,000 samples each second and the CPU gets approximately 6,000 interrupts each second. The long sample time also gives more stable values.

### Changes from the lesson code

- `adc_buf` is `volatile`, because DMA changes it and the program code does not.
- `HAL_UART_ErrorCallback()` sets `uart_busy` to 0. Without this callback, a UART error stops the output.
- The program checks the result of `HAL_ADC_Start_DMA()`.
- `Error_Handler()` turns on the LED on PC13. The LED is active low.
- The closing brace of the `while (1)` loop is inside the `USER CODE 3` section. Thus, the code stays correct after STM32CubeMX generates the code again.

### Build and run

1. Open the project folder in CLion and select the `Debug` CMake preset.
2. Build the project.
3. Write the firmware to the board with the ST-Link.
4. Open the COM port of the USB to TTL adapter at 115200 baud, 8 data bits, no parity and 1 stop bit.
5. Turn the potentiometer. The values change from `0 | 0 mV` to approximately `4095 | 3300 mV`.
