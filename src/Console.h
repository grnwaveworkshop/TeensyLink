// Console - a setup console on the ESP32's own UART (the DevKitC's COM port, 115200): Wi-Fi
// without a phone, and the module's status. `help` lists the commands. The password is echoed as
// '*' and never logged.

#ifndef CONSOLE_H
#define CONSOLE_H

// Starts the console's task; call after nvs_flash_init.
void Console_Start(void);

#endif // CONSOLE_H
