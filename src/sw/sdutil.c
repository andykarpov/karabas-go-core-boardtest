// SD Utility tab for Karabas Board Test (SD2 slot, fits 56 KB BRAM with full 4 KB stack):
//   Tab 1: Card Info (type, CMD13 locked/unlocked, LBA/size, CID, CSD, OCR, SCR, SD_STATUS)
//   Tab 2: SD Status (full 512-bit ACMD13 decoder)
//   Tab 3: Lock / Erase (CMD42 Set/Clear/Force Erase, CMD32/33/38 Erase All, Bruteforce, Edit PWD, Re-detect)
#include <stdarg.h>
#include "app.h"
#include "io.h"
#include "mmio.h"
#include "scr.h"
#include "util.h"

#define SD_SLOW PE_HALF(187) // ~200 kHz init clock
#define SD_FAST PE_HALF(2)   // 12.50 MHz transfer clock

enum {
  C_GO_IDLE = 0, C_SEND_OP = 1, C_SEND_IF = 8, C_SEND_CSD = 9, C_SEND_CID = 10,
  C_SEND_ST = 13, C_SET_BLEN = 16, C_ERASE_S = 32, C_ERASE_E = 33, C_ERASE = 38,
  C_LOCK = 42, C_APP = 55, C_READ_OCR = 58,
  AC_SD_ST = 13, AC_SEND_OP = 41, AC_SEND_SCR = 51
};
enum { CT_NONE, CT_MMC, CT_SD1, CT_SD2, CT_SDHC };
enum { M_NONE, M_CONFIRM_ERASE, M_EDIT_PWD, M_BRUTE };

static uint32_t s_ctl, s_lba, s_bf_cnt;
static uint8_t  s_ctype, s_hc, s_locked, s_st2, s_ok;
static uint8_t  s_r0, s_r8, s_r55, s_r41, s_has;
static uint8_t  s_cid[16], s_csd[16], s_ocr[4], s_scr[8], s_sdst[64];
static uint8_t  s_tab, s_mode, s_msg_col, s_bf_len;
static char     s_pwd[17] = "123";
static char     s_msg[58];
static char     s_bf_pwd[5];

// Tiny formatter: %s, %u, %c, %1..%8 (hex digits)
static void vsfmt(char *dst, const char *fmt, va_list ap) {
  char *p = dst;
  while (*fmt) {
    if (*fmt != '%') { *p++ = *fmt++; continue; }
    char f = *++fmt;
    if (!f) break;
    fmt++;
    if (f == 's') p = str_cpy(p, va_arg(ap, const char *));
    else if (f == 'u') p = fmt_u(p, va_arg(ap, uint32_t));
    else if (f == 'c') *p++ = (char) va_arg(ap, int);
    else if (f >= '1' && f <= '8') p = fmt_hex(p, va_arg(ap, uint32_t), f - '0');
  }
  *p = 0;
}

static void sfmt(char *dst, const char *fmt, ...) {
  va_list ap; va_start(ap, fmt); vsfmt(dst, fmt, ap); va_end(ap);
}

static void rowf(int r, const char *lbl, int col, const char *fmt, ...) {
  char t[64];
  va_list ap; va_start(ap, fmt); vsfmt(t, fmt, ap); va_end(ap);
  page_row(r, lbl, t, col);
}

static void su_set(uint32_t c) { s_ctl = c; IOW(PE_SPI_CTL, c); }
static void su_cs(int on) { su_set(on ? (s_ctl | PE_CS) : (s_ctl & ~PE_CS)); }
static uint8_t su_x(uint8_t b) { IOW(PE_SPI_DATA, b); while (IOR(PE_SPI_CTL) & 1u) ; return (uint8_t) IOR(PE_SPI_DATA); }

static uint8_t su_cmd_raw(uint8_t cmd, uint32_t arg, uint8_t *ex, int elen) {
  uint8_t b[6] = { (uint8_t)(0x40u | cmd), (uint8_t)(arg >> 24), (uint8_t)(arg >> 16), (uint8_t)(arg >> 8), (uint8_t)arg, 0 };
  uint8_t c = 0;
  for (int i = 0; i < 5; i++)
    for (int j = 7; j >= 0; j--) { c <<= 1; if (((b[i] >> j) & 1) ^ ((c >> 7) & 1)) c ^= 0x09; }
  b[5] = (uint8_t)((c << 1) | 1);
  su_x(0xFF);
  for (int i = 0; i < 6; i++) su_x(b[i]);
  uint8_t r = 0xFF;
  for (int i = 0; i < 32 && (r & 0x80u); i++) r = su_x(0xFF);
  for (int i = 0; i < elen; i++) ex[i] = su_x(0xFF);
  return r;
}

static uint8_t su_cmd_cs(uint8_t cmd, uint32_t arg, uint8_t *ex, int elen) {
  su_cs(1);
  uint8_t r = su_cmd_raw(cmd, arg, ex, elen);
  su_cs(0); su_x(0xFF);
  return r;
}

static uint8_t su_acmd_raw(uint8_t ac, uint32_t arg, uint8_t *ex, int elen) {
  uint8_t r = su_cmd_cs(C_APP, 0, 0, 0);
  s_r55 = r;
  if (r > 1u) return r;
  su_cs(1);
  r = su_cmd_raw(ac, arg, ex, elen);
  if (ac == AC_SEND_OP) s_r41 = r;
  return r;
}

static int su_wait_busy(uint32_t ms) {
  uint32_t t0 = now_ms();
  while (now_ms() - t0 < ms) if (su_x(0xFF) == 0xFFu) return 1;
  return 0;
}

static int su_read_reg(uint8_t cmd, int is_acmd, int r2, uint8_t *buf, int len) {
  uint8_t dummy, rc;
  su_cs(1);
  rc = is_acmd ? su_acmd_raw(cmd, 0, r2 ? &dummy : 0, r2) : su_cmd_raw(cmd, 0, 0, 0);
  int ok = 0;
  if (!rc) {
    uint32_t t0 = now_ms();
    for (;;) {
      uint8_t v = su_x(0xFF);
      if (v == 0xFEu) { ok = 1; break; }
      if (v != 0xFFu || now_ms() - t0 > 300u) break;
    }
    if (ok) {
      for (int i = 0; i < len; i++) buf[i] = su_x(0xFF);
      su_x(0xFF); su_x(0xFF);
    }
  }
  su_cs(0); su_x(0xFF);
  return ok;
}

static int su_init_once(void) {
  s_ctype = CT_NONE; s_hc = 0; s_lba = 0; s_locked = 0; s_st2 = 0;
  s_r0 = s_r8 = s_r55 = s_r41 = 0xFF;
  su_set(PE_SD2 | PE_OWN_SD | SD_SLOW);
  if (!(IOR(PE_SPI_CTL) & 4u)) return 1;
  for (int i = 0; i < 16; i++) su_x(0xFF);

  uint8_t r = 0xFF;
  for (int i = 0; i < 10 && r != 1u; i++) {
    if (i) for (int j = 0; j < 64; j++) su_x(0xFF);
    r = su_cmd_cs(C_GO_IDLE, 0, 0, 0);
  }
  s_r0 = r;
  if (r != 1u) return 2;

  uint8_t r7[4];
  s_r8 = su_cmd_cs(C_SEND_IF, 0x1AAu, r7, 4);
  int v2 = (s_r8 == 1u);
  if (v2 && (r7[2] != 1u || r7[3] != 0xAAu)) return 3;

  uint32_t t0 = now_ms();
  int is_mmc = 0, bad = 0;
  if (!v2) {
    r = su_acmd_raw(AC_SEND_OP, 0, 0, 0); su_cs(0); su_x(0xFF);
    is_mmc = (r > 1u);
  }
  for (;;) {
    if (!is_mmc) {
      r = su_acmd_raw(AC_SEND_OP, v2 ? 0x40000000u : 0u, 0, 0); su_cs(0); su_x(0xFF);
    } else {
      r = su_cmd_cs(C_SEND_OP, 0, 0, 0);
    }
    if (!r) break;
    if (r > 1u && ++bad > 20) return 4;
    if (now_ms() - t0 > 2000u) return 5;
  }
  if (v2) {
    if (su_cmd_cs(C_READ_OCR, 0, s_ocr, 4)) return 6;
    s_has |= 4u;
    s_hc = (s_ocr[0] >> 6) & 1u;
    s_ctype = s_hc ? CT_SDHC : CT_SD2;
  } else {
    s_ctype = is_mmc ? CT_MMC : CT_SD1;
    su_cmd_cs(C_SET_BLEN, 512, 0, 0);
  }
  su_set(PE_SD2 | PE_OWN_SD | SD_FAST);
  su_x(0xFF); su_x(0xFF);
  return 0;
}

static void su_probe(void) {
  s_has = 0;
  int rc = su_init_once();
  if (rc && rc != 1) { uint32_t t0 = now_ms(); while (now_ms() - t0 < 150u) ; rc = su_init_once(); }
  s_ok = (rc == 0);
  if (!s_ok) { su_set(0); return; }

  if (!su_cmd_cs(C_SEND_ST, 0, &s_st2, 1)) s_locked = s_st2 & 1u;
  if (!(s_has & 4u) && !su_cmd_cs(C_READ_OCR, 0, s_ocr, 4)) s_has |= 4u;
  if (su_read_reg(C_SEND_CID, 0, 0, s_cid, 16)) s_has |= 1u;
  if (su_read_reg(C_SEND_CSD, 0, 0, s_csd, 16)) {
    s_has |= 2u;
    if (s_csd[0] >> 6) {
      uint32_t cs = ((uint32_t)(s_csd[7] & 0x3Fu) << 16) | ((uint32_t)s_csd[8] << 8) | s_csd[9];
      s_lba = (cs + 1u) << 10;
    } else {
      uint32_t cs = ((uint32_t)(s_csd[6] & 3u) << 10) | ((uint32_t)s_csd[7] << 2) | (s_csd[8] >> 6);
      uint32_t mult = (((s_csd[9] & 3u) << 1) | (s_csd[10] >> 7)) + 2u;
      s_lba = (cs + 1u) << (mult + (s_csd[5] & 15u) - 9u);
    }
  }
  if (!s_locked) {
    if (su_read_reg(AC_SEND_SCR, 1, 0, s_scr, 8)) s_has |= 8u;
    if (su_read_reg(AC_SD_ST, 1, 1, s_sdst, 64)) s_has |= 16u;
  }
  su_set(0);
}

static uint32_t st_bf(int msb, int bits) {
  uint32_t v = 0;
  for (int i = 0; i < bits; i++) {
    int bp = 511 - (msb - i);
    v = (v << 1) | ((s_sdst[bp >> 3] >> (7 - (bp & 7))) & 1u);
  }
  return v;
}

static void hex_row(int r, const char *lbl, const uint8_t *b, int n, int col) {
  char t[36], *p = t;
  for (int i = 0; i < n; i++) p = fmt_hex(p, b[i], 2);
  page_row(r, lbl, t, col);
}

static void su_msg(const char *s, int col) { str_copy_n(s_msg, s, sizeof(s_msg)); s_msg_col = (uint8_t)col; }

static void su_draw(group_t *g) {
  static const char *const ctn[5] = { "None", "MMC", "SD v1", "SD v2", "SDHC/XC" };
  static const char *const tabs[3] = { "1:Info", "2:SD Status", "3:Lock/Erase" };

  for (int r = PROW; r < ROWS - 2; r++) scr_fill(PX, r, COLS - PX - 1, C_NONE);
  for (int i = 0; i < 3; i++)
    scr_button(PX + i * 16, PROW, 15, tabs[i], s_tab == i ? C_ACTIVE : C_BUTTON, s_tab == i ? C_TEXT_A : C_TEXT, 0, -2);

  if (!s_ok) {
    if (s_r0 == 0xFFu && !(IOR(PE_SPI_CTL) & 4u)) {
      page_row(2, "SD2", "No card in slot (insert & press R)", C_DIM);
      set_status(g, ST_NA, "no card");
    } else {
      rowf(2, "SD2", C_FAIL, "Init fail r0=%2 r8=%2 r55=%2 r41=%2", s_r0, s_r8, s_r55, s_r41);
      set_status(g, ST_FAIL, "init err");
    }
    page_hint("R: Re-detect SD2   Esc: Back");
    return;
  }

  const char *cn = ctn[s_ctype < 5 ? s_ctype : 0];
  rowf(2, "Card", s_locked ? C_FAIL : C_PASS, "%s  %s (%2)", cn, s_locked ? "LOCKED" : "unlocked", s_st2);
  set_status(g, ST_PASS, s_locked ? "LOCKED" : cn);

  if (s_tab == 0) {
    uint32_t kb = s_lba >> 1;
    if (!(s_has & 2u)) page_row(3, "Size", "?", C_TEXT);
    else if (kb >= 1048576u) rowf(3, "Size", C_TEXT, "%u.%u GB (%u LBA)", kb >> 20, ((kb >> 10) & 1023u) * 10u >> 10, s_lba);
    else rowf(3, "Size", C_TEXT, "%u MB (%u LBA)", kb >> 10, s_lba);
    if (s_has & 1u) {
      char nm[6];
      for (int i = 0; i < 5; i++) nm[i] = (s_cid[3 + i] >= 32 && s_cid[3 + i] < 127) ? (char)s_cid[3 + i] : '?';
      nm[5] = 0;
      uint32_t ym = ((uint32_t)(s_cid[13] & 15u) << 8) | s_cid[14];
      rowf(4, "CID", C_TEXT, "MID:%2 \"%s\" v%u.%u %u/%u", s_cid[0], nm, s_cid[8] >> 4, s_cid[8] & 15u, 2000u + (ym >> 4), ym & 15u);
      hex_row(5, "CID hex", s_cid, 16, C_DIM);
    }
    if (s_has & 2u) {
      rowf(6, "CSD", C_TEXT, "v%u.0  TRAN:%2", (s_csd[0] >> 6) + 1u, s_csd[3]);
      hex_row(7, "CSD hex", s_csd, 16, C_DIM);
    }
    if (s_has & 4u)
      rowf(8, "OCR", C_TEXT, "%2%2%2%2  (CCS=%u)", s_ocr[0], s_ocr[1], s_ocr[2], s_ocr[3], (s_ocr[0] >> 6) & 1u);
    if (s_has & 8u) hex_row(9, "SCR", s_scr, 8, C_TEXT);
    if (s_has & 16u) {
      for (int i = 0; i < 4; i++) hex_row(10 + i, i ? "" : "SD_STAT", s_sdst + i * 16, 16, C_DIM);
    } else if (s_locked) page_row(10, "SCR/STAT", "Unavailable while LOCKED", C_RUN);
  } else if (s_tab == 1) {
    if (!(s_has & 16u)) {
      page_row(4, "ACMD13", s_locked ? "Unavailable while LOCKED" : "Not read", C_RUN);
    } else {
      static const uint8_t cls[5] = { 0, 2, 4, 6, 10 };
      uint32_t sc = st_bf(447, 8), vsc = st_bf(391, 8);
      rowf(4, "Speed", C_TEXT, "Class %u (%2) UHS:U%u App:A%u", sc < 5 ? cls[sc] : sc, sc, st_bf(399, 4), st_bf(343, 4));
      rowf(5, "Video/Bus", C_TEXT, "V%u (%2) Perf:%2 Bus:%ubit", vsc, vsc, st_bf(439, 8), st_bf(511, 2) == 2 ? 4u : 1u);
      rowf(6, "Sec/Prot", C_TEXT, "Sec:%c Type:%4 Prot:%8", st_bf(509, 1) ? 'Y' : 'N', st_bf(495, 16), st_bf(479, 32));
      rowf(7, "AU Size", C_TEXT, "AU:%1 UHS_AU:%1 VSC_AU:%3", st_bf(431, 4), st_bf(395, 4), st_bf(377, 10));
      rowf(8, "Erase", C_TEXT, "Size:%4 Tmo:%2 Off:%1", st_bf(423, 16), st_bf(407, 6), st_bf(401, 2));
      rowf(9, "Features", C_TEXT, "CQ:%u Cache:%c Disc:%c FULE:%c MT:%u NCE:%u", st_bf(327, 5), st_bf(330, 1) ? 'Y' : 'N',
           st_bf(313, 1) ? 'Y' : 'N', st_bf(312, 1) ? 'Y' : 'N', st_bf(335, 1), st_bf(334, 1));
      rowf(10, "Suspend", C_TEXT, "SUS_ADDR:%6", st_bf(367, 22));
      for (int i = 0; i < 4; i++) hex_row(12 + i, i ? "" : "Raw hex", s_sdst + i * 16, 16, C_DIM);
    }
  } else {
    static const char *const act[7] = {
      "Set password         (CMD42 SET_PWD)",
      "Clear password       (CMD42 CLR_PWD)",
      "Force Erase card     (CMD42 locked!)",
      "Erase ALL sectors    (CMD32/33/38!)",
      "Bruteforce password  (Esc to stop)",
      "Edit password        (up to 16 chars)",
      "Re-detect card       (hot-swap SD2)"
    };
    static const char keys[] = "456789R";
    rowf(3, "Password", s_mode == M_EDIT_PWD ? C_RUN : C_TEXT, "'%s%s'", s_pwd, s_mode == M_EDIT_PWD ? "_" : "");
    for (int i = 0; i < 7; i++) {
      char kbuf[4] = { '[', keys[i], ']', 0 };
      page_row(5 + i, kbuf, act[i], (i == 2 || i == 3) ? C_FAIL : C_TEXT);
    }
    if (s_msg[0]) page_row(13, "Result", s_msg, s_msg_col);
  }
  page_hint(s_mode == M_EDIT_PWD ? "Type pwd  Bksp:Del  Enter:Save  Esc:Cancel" :
            s_mode == M_CONFIRM_ERASE ? "CONFIRM WIPE ALL:  Y = Erase   Esc/N = Cancel" :
            s_mode == M_BRUTE ? "Bruteforcing...  Press Esc to stop" :
            "1-3:Tabs  4-9:Action  R:Re-detect  Esc:Back");
}

static uint8_t su_cmd42(uint8_t flags, const char *pwd) {
  int plen = (flags & 8u) ? 0 : str_len(pwd);
  su_set(PE_SD2 | PE_OWN_SD | SD_FAST);
  uint8_t rc = su_cmd_cs(C_SET_BLEN, (uint32_t)((flags & 8u) ? 1 : plen + 2), 0, 0);
  if (!rc) {
    su_cs(1);
    rc = su_cmd_raw(C_LOCK, 0, 0, 0);
    if (!rc) {
      su_x(0xFF); su_x(0xFE); su_x(flags);
      if (!(flags & 8u)) { su_x((uint8_t)plen); for (int i = 0; i < plen; i++) su_x((uint8_t)pwd[i]); }
      su_x(0xFF); su_x(0xFF);
      uint8_t dr = su_x(0xFF);
      if ((dr & 0x1Fu) != 5u) rc = 0xE0u | (dr & 0x1Fu);
      else if (!su_wait_busy(flags & 8u ? 15000u : 2000u)) rc = 0xFEu;
    }
    su_cs(0); su_x(0xFF);
    if (!s_hc) su_cmd_cs(C_SET_BLEN, 512, 0, 0);
    if (!rc) {
      uint8_t st2 = 0;
      rc = su_cmd_cs(C_SEND_ST, 0, &st2, 1);
      if (!rc && (st2 & 2u)) rc = 0xEEu;
    }
  }
  su_set(0);
  return rc;
}

static uint8_t su_erase_all(void) {
  if (!s_lba) return 0xFDu;
  uint32_t end_a = s_hc ? (s_lba - 1u) : ((s_lba - 1u) << 9);
  su_set(PE_SD2 | PE_OWN_SD | SD_FAST);
  uint8_t rc = su_cmd_cs(C_ERASE_S, 0, 0, 0);
  if (!rc) rc = su_cmd_cs(C_ERASE_E, end_a, 0, 0);
  if (!rc) {
    su_cs(1);
    rc = su_cmd_raw(C_ERASE, 0, 0, 0);
    if (!rc && !su_wait_busy(30000u)) rc = 0xFEu;
    su_cs(0); su_x(0xFF);
  }
  su_set(0);
  return rc;
}

static void su_report(const char *op, uint8_t rc) {
  char t[58];
  if (!rc) sfmt(t, "%s: OK", op);
  else if (rc == 0xEEu) sfmt(t, "%s: FAILED", op);
  else sfmt(t, "%s: ERR 0x%2", op, rc);
  su_msg(t, rc ? C_FAIL : C_PASS);
}

static void su_do_cmd42(uint8_t flags, const char *pwd, const char *op) {
  uint8_t rc = su_cmd42(flags, pwd);
  su_probe();
  su_report(op, rc);
}

static char hid_char(int k) {
  int sh = (R_KBD0 & 0x22u) != 0;
  if (k >= 0x04 && k <= 0x1D) return (char)((sh ? 'A' : 'a') + k - 0x04);
  if (k >= 0x1E && k <= 0x27) return (sh ? "!@#$%^&*()" : "1234567890")[k - 0x1E];
  return k == K_SPACE ? ' ' : k == 0x2D ? (sh ? '_' : '-') : k == 0x2E ? (sh ? '+' : '=') : 0;
}

void sdutil_open(group_t *g) { s_tab = 0; s_mode = M_NONE; s_msg[0] = 0; g->v[7] = 1; su_probe(); su_draw(g); }
void sdutil_close(group_t *g) { s_mode = M_NONE; g->v[7] = 0; su_set(0); }

void sdutil_tick(group_t *g) {
  if (s_mode != M_BRUTE) return;
  for (int n = 0; n < 8; n++) {
    s_bf_cnt++;
    if (!su_cmd42(2u, s_bf_pwd)) {
      str_copy_n(s_pwd, s_bf_pwd, sizeof(s_pwd));
      s_mode = M_NONE; su_probe();
      char t[58]; sfmt(t, "FOUND: '%s'", s_pwd); su_msg(t, C_PASS); su_draw(g);
      return;
    }
    int pos = (int)s_bf_len - 1;
    while (pos >= 0 && s_bf_pwd[pos] >= 126) s_bf_pwd[pos--] = 32;
    if (pos >= 0) s_bf_pwd[pos]++;
    else if (s_bf_len < 4) { s_bf_len++; for (int i = 0; i < s_bf_len; i++) s_bf_pwd[i] = 32; s_bf_pwd[s_bf_len] = 0; }
    else { s_mode = M_NONE; su_msg("Not found", C_FAIL); su_draw(g); return; }
  }
  rowf(13, "Result", C_RUN, "Trying '%s' (#%u)", s_bf_pwd, s_bf_cnt);
}

void sdutil_key(group_t *g, int k) {
  if (s_mode == M_BRUTE) {
    if (k == K_ESC) { s_mode = M_NONE; su_msg("Stopped", C_RUN); su_draw(g); }
    return;
  }
  if (s_mode == M_EDIT_PWD) {
    if (k == K_ESC || k == K_ENTER) { s_mode = M_NONE; su_msg(k == K_ENTER ? "Saved" : "Cancelled", C_TEXT); }
    else {
      int len = str_len(s_pwd);
      if (k == K_BKSP) { if (len) s_pwd[len - 1] = 0; }
      else { char ch = hid_char(k); if (ch && len < 16) { s_pwd[len] = ch; s_pwd[len + 1] = 0; } }
    }
    su_draw(g); return;
  }
  if (s_mode == M_CONFIRM_ERASE) {
    s_mode = M_NONE;
    if (k == K_Y) { page_row(13, "Result", "Erasing...", C_RUN); uint8_t rc = su_erase_all(); su_probe(); su_report("Erase all", rc); }
    else su_msg("Cancelled", C_DIM);
    su_draw(g); return;
  }
  if (k == K_ESC) { g->v[7] = 2; return; }
  if (k >= 0x1E && k <= 0x20) { s_tab = (uint8_t)(k - 0x1E); su_draw(g); return; }
  if (k == K_LEFT || k == K_RIGHT) { s_tab = (uint8_t)((s_tab + (k == K_RIGHT ? 1 : 2)) % 3); su_draw(g); return; }
  if (k == K_R) { s_msg[0] = 0; su_probe(); su_draw(g); return; }
  if (s_tab != 2 || !s_ok) return;

  if (k == 0x21)      su_do_cmd42(5u, s_pwd, "Set pwd");
  else if (k == 0x22) su_do_cmd42(2u, s_pwd, "Clear pwd");
  else if (k == 0x23) { page_row(13, "Result", "Force erasing...", C_RUN); su_do_cmd42(8u, 0, "Force erase"); }
  else if (k == 0x24) { s_mode = M_CONFIRM_ERASE; su_msg("Press Y to WIPE all sectors, Esc/N to cancel", C_FAIL); }
  else if (k == 0x25) { s_mode = M_BRUTE; s_bf_cnt = 0; s_bf_len = 1; s_bf_pwd[0] = 32; s_bf_pwd[1] = 0; su_msg("Starting...", C_RUN); }
  else if (k == 0x26) { s_mode = M_EDIT_PWD; s_msg[0] = 0; }
  else return;
  su_draw(g);
}
