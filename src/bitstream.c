#include "huffman.h"
int huff_bs_open_read(huff_bs_t *bs, FILE *fp, size_t winsz)
{
    memset(bs, 0, sizeof *bs);
    bs->fp = fp; bs->mode = HUFF_BS_READ; bs->winsz = winsz;
    bs->win = (uint8_t *)malloc(winsz);
    return bs->win ? HUFF_OK : HUFF_ERR_MEM;
}
int huff_bs_open_write(huff_bs_t *bs, FILE *fp, size_t winsz)
{
    memset(bs, 0, sizeof *bs);
    bs->fp = fp; bs->mode = HUFF_BS_WRITE; bs->winsz = winsz;
    bs->win = (uint8_t *)malloc(winsz);
    return bs->win ? HUFF_OK : HUFF_ERR_MEM;
}
void huff_bs_close(huff_bs_t *bs)
{
    if (!bs) return;
    if (bs->mode == HUFF_BS_WRITE) huff_bs_flush(bs);
    free(bs->win);
    memset(bs, 0, sizeof *bs);
}
/*  Keep >= 56 valid bits so any peek of up to 56 bits succeeds.
 *  Also heals a negative `avail` (over-skip past EOF), which in the
 *  original caused a negative shift (UB) on the next refill.            */
void huff_bs_refill(huff_bs_t *bs)
{
    if (HUFF_UNLIKELY(bs->avail < 0)) { bs->buf = 0; bs->avail = 0; }
    while (bs->avail <= 56 && !bs->eof) {
        if (bs->wpos >= bs->wfill) {
            bs->wfill = fread(bs->win, 1, bs->winsz, bs->fp);
            bs->wpos  = 0;
            if (bs->wfill == 0) { bs->eof = 1; return; }
        }
        bs->buf   |= (uint64_t)bs->win[bs->wpos++] << bs->avail;
        bs->avail += 8;
    }
}
void huff_bs_write(huff_bs_t *bs, uint64_t bits, int n)
{
    if (n <= 0) return;
    bs->buf   |= (bits & ((1ULL << n) - 1)) << bs->avail;
    bs->avail += n;
    while (bs->avail >= 8) {
        if (bs->wpos >= bs->winsz) {
            if (fwrite(bs->win, 1, bs->wpos, bs->fp) != bs->wpos) bs->err = 1;
            bs->wpos = 0;
        }
        bs->win[bs->wpos++] = (uint8_t)(bs->buf & 0xFF);
        bs->buf >>= 8;
        bs->avail -= 8;
    }
}
void huff_bs_flush(huff_bs_t *bs)
{
    if (bs->mode != HUFF_BS_WRITE) return;
    if (bs->avail > 0) {                       /* drain partial byte */
        if (bs->wpos >= bs->winsz) {
            if (fwrite(bs->win, 1, bs->wpos, bs->fp) != bs->wpos) bs->err = 1;
            bs->wpos = 0;
        }
        bs->win[bs->wpos++] = (uint8_t)(bs->buf & 0xFF);
        bs->buf = 0; bs->avail = 0;
    }
    if (bs->wpos > 0) {
        if (fwrite(bs->win, 1, bs->wpos, bs->fp) != bs->wpos) bs->err = 1;
        bs->wpos = 0;
    }
}