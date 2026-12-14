/* kernel/audio.c — Intel AC97 audio driver per HyenaOS
 *
 * Supporta:
 *  - Rilevamento controller AC97 via PCI class scan (0x04/0x01)
 *    oppure vendor/device Intel ICH (0x8086/0x2415, 0x2445, 0x24C5, 0x24D5)
 *  - Inizializzazione NAM (mixer: volume master, PCM, sample rate 22050 Hz)
 *  - PCM Output via NABM bus master DMA (Buffer Descriptor List)
 *  - audio_beep(freq_hz, duration_ms): genera onda quadra 16-bit mono
 *
 * QEMU: aggiungere `-soundhw ac97` oppure `-device AC97` alla riga QEMU.
 */

#include "../include/audio.h"
#include "../include/pci.h"
#include "../include/pmm.h"
#include "../include/io.h"
#include <stdint.h>

/* ── NABM register offsets (PCM Out channel base = 0x10) ────────────────── */
#define NABM_PCO_BDBAR  0x10u   /* 4 byte: Buffer Descriptor Base Address   */
#define NABM_PCO_CIV    0x14u   /* 1 byte: Current Index Value               */
#define NABM_PCO_LVI    0x15u   /* 1 byte: Last Valid Index                  */
#define NABM_PCO_SR     0x16u   /* 2 byte: Status Register                  */
#define NABM_PCO_PICB   0x18u   /* 2 byte: Position In Current Buffer        */
#define NABM_PCO_CR     0x1Bu   /* 1 byte: Control Register                  */

/* NABM global control */
#define NABM_GLOB_CNT   0x2Cu   /* 4 byte: Global Control                    */
#define NABM_GLOB_STS   0x30u   /* 4 byte: Global Status                     */

/* CR bits */
#define CR_RPBM   0x01u   /* Run/Pause Bus Master                            */
#define CR_PRST   0x02u   /* Reset                                           */
#define CR_IOC    0x10u   /* Interrupt on Completion Enable                  */

/* SR bits */
#define SR_LVBCI  0x04u   /* Last Valid Buffer Completion Interrupt           */
#define SR_BCIS   0x08u   /* Buffer Completion Interrupt Status               */

/* ── NAM (mixer) register offsets ──────────────────────────────────────────*/
#define NAM_RESET       0x00u   /* write any → reset codec                   */
#define NAM_MASTER_VOL  0x02u   /* master volume (mute+L+R, 0=max)           */
#define NAM_PCM_VOL     0x18u   /* PCM output volume                         */
#define NAM_SAMPLE_RATE 0x2Cu   /* PCM sample rate (front DAC)               */

/* ── Buffer Descriptor entry ─────────────────────────────────────────────── */
typedef struct __attribute__((packed)) {
    uint32_t addr;   /* physical address of PCM buffer                       */
    uint16_t len;    /* number of 16-bit samples in this buffer              */
    uint16_t flags;  /* bit15=IOC (interrupt on completion), bit14=BUP       */
} ac97_bd_t;

#define BD_IOC  0x8000u
#define BD_BUP  0x4000u
#define BD_COUNT 2       /* numero di buffer descriptor nella lista          */

/* ── Stato driver ────────────────────────────────────────────────────────── */
static int      g_ready   = 0;
static uint16_t g_nam     = 0;   /* I/O base NAM  (BAR0)                    */
static uint16_t g_nabm    = 0;   /* I/O base NABM (BAR1)                    */
static uint32_t g_sample_rate = 22050u;

/* DMA memory: Buffer Descriptor List + PCM buffer */
static ac97_bd_t *g_bdl    = 0;  /* Buffer Descriptor List (BD_COUNT entry) */
static int16_t   *g_pcmbuf = 0;  /* PCM sample buffer (1 pagina = 2048 campioni 16-bit) */
#define PCM_BUF_SAMPLES  2048u   /* campioni per buffer (4 KB / 2)           */

/* ── I/O helpers ─────────────────────────────────────────────────────────── */
static inline uint16_t nam_r16(uint16_t reg)         { return inw((uint16_t)(g_nam + reg)); }
static inline void      nam_w16(uint16_t reg, uint16_t v) { outw((uint16_t)(g_nam + reg), v); }
static inline uint8_t   nabm_r8 (uint16_t reg)       { return inb((uint16_t)(g_nabm + reg)); }
static inline void      nabm_w8 (uint16_t reg, uint8_t  v) { outb((uint16_t)(g_nabm + reg), v); }
static inline void      nabm_w32(uint16_t reg, uint32_t v) { outl((uint16_t)(g_nabm + reg), v); }

/* ── Ricerca AC97 su PCI ─────────────────────────────────────────────────── */
static int pci_find_ac97(uint8_t *bus_o, uint8_t *dev_o, uint8_t *func_o) {
    /* Noti device ID Intel ICH AC97 */
    static const uint16_t devices[] = {
        0x2415u,   /* 82801AA (ICH)      */
        0x2425u,   /* 82801AB (ICH0)     */
        0x2445u,   /* 82801BA (ICH2)     */
        0x24C5u,   /* 82801DB (ICH4)     */
        0x24D5u,   /* 82801EB (ICH5)     */
        0x25A6u,   /* ESB                */
        0x266Eu,   /* 82801FB (ICH6)     */
        0x27DEu,   /* 82801GB (ICH7)     */
        0u
    };
    for (int i = 0; devices[i]; i++) {
        if (pci_find_device(0x8086u, devices[i], bus_o, dev_o, func_o))
            return 1;
    }
    /* Fallback: class scan (Multimedia Audio = 0x0401) */
    for (uint8_t bus = 0; bus < 32; bus++) {
        for (uint8_t d = 0; d < 32; d++) {
            uint32_t id0 = pci_read32(bus, d, 0, 0);
            if ((id0 & 0xFFFFu) == 0xFFFFu) continue;
            uint8_t nfunc = (pci_read32(bus, d, 0, 0x0Cu) >> 16) & 0x80u ? 8u : 1u;
            for (uint8_t f = 0; f < nfunc; f++) {
                uint32_t cc = pci_read32(bus, d, f, 0x08u);
                if ((cc >> 16) == 0x0401u) {
                    *bus_o = bus; *dev_o = d; *func_o = f;
                    return 1;
                }
            }
        }
    }
    return 0;
}

/* ── audio_init ──────────────────────────────────────────────────────────── */
int audio_init(void) {
    uint8_t bus, dev, func;
    if (!pci_find_ac97(&bus, &dev, &func)) return 0;

    pci_enable_busmaster(bus, dev, func);

    /* BAR0 = NAM (I/O), BAR1 = NABM (I/O) */
    uint32_t bar0 = pci_bar(bus, dev, func, 0);
    uint32_t bar1 = pci_bar(bus, dev, func, 1);
    if (!(bar0 & 1u) || !(bar1 & 1u)) return 0;   /* devono essere I/O space */
    g_nam  = (uint16_t)(bar0 & 0xFFFCu);
    g_nabm = (uint16_t)(bar1 & 0xFFFCu);

    /* Reset codec */
    nam_w16(NAM_RESET, 0u);
    for (int i = 0; i < 10000; i++) inb(0x80u);   /* attendi ~10µs */

    /* Verifica: il codec deve riportare un ID diverso da 0xFFFF */
    if (nam_r16(NAM_MASTER_VOL) == 0xFFFFu) return 0;

    /* Volume: 0x0000 = massimo, 0x8000 = muted */
    nam_w16(NAM_MASTER_VOL, 0x0000u);   /* master volume max  */
    nam_w16(NAM_PCM_VOL,    0x0000u);   /* PCM volume max     */

    /* Sample rate: 22050 Hz */
    nam_w16(NAM_SAMPLE_RATE, (uint16_t)g_sample_rate);
    /* Rileggi per verificare che il codec supporti la frequenza */
    g_sample_rate = (uint32_t)nam_r16(NAM_SAMPLE_RATE);
    if (g_sample_rate == 0u) g_sample_rate = 22050u;

    /* Alloca DMA memory: BDL + PCM buffer */
    uint8_t *page1 = (uint8_t *)pmm_alloc_frame();   /* BDL: 32 × 8 = 256 byte (dentro 4 KB) */
    if (!page1) return 0;
    uint8_t *page2 = (uint8_t *)pmm_alloc_frame();   /* PCM buffer: 4 KB (2048 campioni 16-bit) */
    if (!page2) return 0;

    g_bdl    = (ac97_bd_t *)page1;
    g_pcmbuf = (int16_t   *)page2;

    /* Reset PCO channel */
    nabm_w8(NABM_PCO_CR, CR_PRST);
    for (int i = 0; i < 1000; i++) inb(0x80u);
    nabm_w8(NABM_PCO_CR, 0u);

    g_ready = 1;
    return 1;
}

/* ── audio_beep ──────────────────────────────────────────────────────────── */
void audio_beep(uint32_t freq_hz, uint32_t duration_ms) {
    if (!g_ready) return;
    /* Se il bus master è già in esecuzione, aspetta che finisca (polling) */
    if (nabm_r8(NABM_PCO_CR) & CR_RPBM) return;

    if (freq_hz == 0u) freq_hz = 880u;
    if (duration_ms == 0u) duration_ms = 100u;
    if (duration_ms > 500u) duration_ms = 500u;

    /* Numero di campioni totali (mono 16-bit) */
    uint32_t total = g_sample_rate * duration_ms / 1000u;
    if (total > PCM_BUF_SAMPLES) total = PCM_BUF_SAMPLES;

    /* Genera onda quadra: periodo in campioni = sample_rate / freq_hz */
    uint32_t period = g_sample_rate / freq_hz;
    if (period < 2u) period = 2u;
    uint32_t half   = period / 2u;

    int16_t amp = 16384;   /* ampiezza ~50% del range 16-bit */
    for (uint32_t i = 0; i < total; i++) {
        /* Attenuazione con fade-out nell'ultimo 20% per ridurre il click */
        int16_t a = amp;
        if (i > total * 4u / 5u) {
            uint32_t rem = total - i;
            uint32_t fade_len = total - total * 4u / 5u;
            a = (int16_t)((int32_t)amp * (int32_t)rem / (int32_t)fade_len);
        }
        g_pcmbuf[i] = ((i % period) < half) ? a : (int16_t)-a;
    }

    /* Imposta Buffer Descriptor List: un unico buffer mono */
    g_bdl[0].addr  = (uint32_t)(uint64_t)g_pcmbuf;
    g_bdl[0].len   = (uint16_t)total;
    g_bdl[0].flags = BD_IOC;   /* segnala completamento */

    /* Ferma il canale e reimposta */
    nabm_w8(NABM_PCO_CR, 0u);
    for (int i = 0; i < 1000; i++) inb(0x80u);

    /* Scrivi indirizzo BDL */
    nabm_w32(NABM_PCO_BDBAR, (uint32_t)(uint64_t)g_bdl);

    /* Last Valid Index = 0 (un solo buffer) */
    nabm_w8(NABM_PCO_LVI, 0u);

    /* Avvia DMA */
    nabm_w8(NABM_PCO_CR, CR_RPBM);
}

int audio_ready(void) { return g_ready; }
