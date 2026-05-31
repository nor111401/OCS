# OCS

STM32F407VETx oscilloscope starter project.

## Data Path

- ADC input: `ADC1_IN0` on `PA0`
- Sampling trigger: `TIM1 TRGO`, 20 kHz with the current 16 MHz HSI clock
- ADC transfer: DMA2 Stream0 circular buffer, 12-bit right-aligned samples
- PC link: `USART1_TX` on `PA9`, `USART1_RX` on `PA10`, 921600 baud, 8N1

## Serial Frame

Each half DMA buffer is sent as one binary frame:

```text
byte 0..2: "OCS"
byte 3..4: payload length, little endian
payload: 64 little-endian uint16_t ADC samples
```

The ADC value range is 0 to 4095.

## PC Tool

`PC_Tool/OCS_Serial_Oscilloscope.exe` displays the USART1 binary stream as a waveform on Windows.

Default serial settings:

- Port: `COM3`
- Baud rate: `921600`
- Format: `8N1`

To rebuild the PC tool, run `PC_Tool/build_pc_tool.bat`.
