#ifndef CONFIG_H
#define CONFIG_H

/* ── Persistent key-value config store ──────────────────────────────────────
 * Salva le impostazioni di sistema su /mnt/system/config (FAT32), una riga
 * "chiave=valore" per voce.  Caricato all'avvio (config_load) e riscritto ad
 * ogni modifica (config_set).  Rende persistenti le impostazioni tra i riavvii
 * — primo mattone del modello "boot immutabile + volume dati persistente".   */

/* Crea il layout /mnt/{system,home,bin} se assente (idempotente). */
void        fs_layout_init(void);

/* Carica il config da disco e applica le impostazioni note (layout tastiera,
 * hostname).  Chiamato una volta all'avvio dopo il mount FAT32.              */
void        config_load(void);

/* Ritorna il valore associato a `key`, oppure NULL se assente. */
const char *config_get(const char *key);

/* Imposta key=val in memoria, riscrive il config su disco e applica l'effetto
 * se `key` è una impostazione nota.  Ritorna 1 su successo, 0 su errore I/O.  */
int         config_set(const char *key, const char *val);

/* Hostname corrente (default "hyena" se non impostato). */
const char *config_hostname(void);

#endif /* CONFIG_H */
