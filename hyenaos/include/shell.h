#pragma once

void shell_task(void);

/* Spawn diretto di un ELF Linux (per il WM/dock: lancio app senza busybox).
 * Ritorna il tid o -1.  DA CHIAMARE IN CONTESTO TASK (es. wm_service). */
int  shell_spawn_path(const char *path);
int  shell_spawn_path_arg(const char *path, const char *arg);
