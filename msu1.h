#ifndef MSU1_H
#define MSU1_H

void msu1_select_rom(const char *name);
void msu1_poll(void);
void msu1_reset(void);
char msu1_status_line(char *line);

#endif
