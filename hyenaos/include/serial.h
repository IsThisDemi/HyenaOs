#pragma once

void serial_init(void);
void serial_putchar(char c);   /* cooked: translates \n→\r\n, \b→\b \b */
int  serial_data_ready(void);
char serial_read(void);        /* blocking raw read from COM1 */
