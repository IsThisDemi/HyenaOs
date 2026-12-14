#ifndef AUTH_H
#define AUTH_H
#include <stdint.h>

/* ── Autenticazione & database utenti ───────────────────────────────────────
 * Utenti persistiti su /mnt/system/users, una riga per utente:
 *   name:uid:gid:iterations:salt_hex:hash_hex
 * Le password sono conservate come PBKDF2-HMAC-SHA256(salt, iter) — mai in
 * chiaro.  Al primo avvio si crea l'utente `root` (password di default "root",
 * da cambiare).                                                               */

#define AUTH_MAX_USERS 16
#define AUTH_NAME_MAX  32

/* Carica il database utenti dal disco; crea root se assente.  1 = ok. */
int  auth_init(void);

/* Verifica le credenziali.  Se ok, scrive uid/gid e ritorna 1; altrimenti 0. */
int  auth_verify(const char *name, const char *pass, uint32_t *uid, uint32_t *gid);

/* Crea un nuovo utente (solo root dovrebbe chiamarlo).  1 = ok, 0 = errore. */
int  auth_add_user(const char *name, const char *pass, uint32_t uid, uint32_t gid);

/* Cambia la password di un utente esistente.  1 = ok. */
int  auth_set_password(const char *name, const char *pass);

/* Enumerazione utenti (per un comando tipo `users`). */
int  auth_user_count(void);
const char *auth_user_name(int idx, uint32_t *uid_out);

/* Nome utente da uid (o NULL). */
const char *auth_name_for_uid(uint32_t uid);

#endif /* AUTH_H */
