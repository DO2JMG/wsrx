#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#ifdef CYGWIN
  #include <fcntl.h>
  #include <io.h>
#endif

#ifdef VERSION_JSN
  #include "version_jsn.h"
#endif

#include "demod_mod.h"

typedef struct {
    i8_t vbs;
    i8_t raw;
    i8_t crc;
    i8_t ecc;
    i8_t sat;
    i8_t ptu;
    i8_t inv;
    i8_t aut;
    i8_t jsn;
    i8_t slt;
} option_t;

#define BITS            (10)
#define STDFRMLEN       (220)
#define FRAME_LEN       (220)
#define BITFRAME_LEN    (FRAME_LEN*BITS)
#define FRMBYTE_STD     (108)

typedef struct {
    int out;
    int frnr;
    ui32_t SNu32;
    int week; int timems; int gpssec;
    int std; int min; float sek;
    double lat; double lon; double alt;
    double vH; double vD; double vV;
    float T; float _RH; float Trh; float RH;
    ui16_t status;
    ui8_t frame[FRAME_LEN+4];
    ui8_t frame_bits[BITFRAME_LEN+8];
    int jsn_freq;
    option_t option;
} gpx_t;

#define HEADLEN 40
#define FRAMESTART ((HEADLEN)/BITS)

static char imet54_header[] =
                                "0000000001""0101010101""0001001001""0001001001";

#define BAUD_RATE 4798

static int de8n1(ui8_t *in, ui8_t *out, int len) {
    int n = 0;

    for (n = 0; n < len; n++) {
        if (n % 10 > 0 && n % 10 < 9) {
            *out = in[n];
            out++;
        }
    }

    return 0;
}

static int deinter64(ui8_t *in, ui8_t *out, int len) {
    int i, j;
    int n = 0;
    unsigned char bits64[8][8];

    while (n+64 <= len)
    {
        for (i = 0; i < 8; i++) {
            for (j = 0; j < 8; j++) out[n + 8*j+i] = in[n + 8*i+j];
        }
        n += 64;
    }
    return len - n;
}

static ui8_t G[8][4] =
                       {{ 1, 1, 0, 1},
                        { 1, 0, 1, 1},
                        { 1, 0, 0, 0},
                        { 0, 1, 1, 1},
                        { 0, 1, 0, 0},
                        { 0, 0, 1, 0},
                        { 0, 0, 0, 1},
                        { 1, 1, 1, 0}};
static ui8_t H[4][8] =
                       {{ 1, 0, 1, 0, 1, 0, 1, 0},
                        { 0, 1, 1, 0, 0, 1, 1, 0},
                        { 0, 0, 0, 1, 1, 1, 1, 0},
                        { 1, 1, 1, 1, 1, 1, 1, 1}};
static ui8_t He[8] = { 0x9, 0xA, 0xB, 0xC, 0xD, 0xE, 0xF, 0x8};
static ui32_t bits2val_le(ui8_t *bits, int len) {
    int j;
    ui32_t val;
    if ((len < 0) || (len > 32)) return -1;
    val = 0;
    for (j = 0; j < len; j++) {
        val |= bits[j] << j;
    }
    return val;
}

static int check(ui8_t code[8]) {
    int i, j;
    ui32_t synval = 0;
    ui8_t syndrom[4];
    int ret=0;

    for (i = 0; i < 4; i++) {
        syndrom[i] = 0;
        for (j = 0; j < 8; j++) {
            syndrom[i] ^= H[i][j] & code[j];
        }
    }
    synval = bits2val_le(syndrom, 4);
    if (synval) {
        ret = -1;
        for (j = 0; j < 8; j++) {
            if (synval == He[j]) {
                ret = j+1;
                break;
            }
        }
    }
    else ret = 0;
    if (ret > 0) code[ret-1] ^= 0x1;

    return ret;
}

static ui8_t ham_lut[16] = { 0x00, 0x87, 0x99, 0x1E, 0xAA, 0x2D, 0x33, 0xB4,
                             0x4B, 0xCC, 0xD2, 0x55, 0xE1, 0x66, 0x78, 0xFF };
static ui8_t hamming(int opt_ecc, ui8_t *cwb, ui8_t *sym) {
    int j;
    int ecc = 0;
    ui8_t byt = 0;
    ui8_t nib = 0;
    ui8_t ret = 0;

    if (opt_ecc) {
        ecc = check(cwb);
    }

    byt = 0;
    for (j = 0; j < 8; j++) {
        byt |= (cwb[j]&1) << j;
    }

    for (nib = 0; nib < 16; nib++) {
        if (byt == ham_lut[nib]) break;
    }
    *sym = nib;

    if (ecc < 0 || nib >= 16) ret = 0xF0;
    else if (ecc > 0)         ret = 1;
    else                      ret = 0;

    return ret;
}

static int crc32ok(ui8_t *bytes, int len) {
    ui32_t poly0 = 0x0EDB;
    ui32_t poly1 = 0x8260;
    int n = 104;
    int b = 0;
    ui32_t c0 = 0x48EB;
    ui32_t c1 = 0x1ACA;
    ui32_t nx_c0 = c0;
    ui32_t nx_c1 = c1;

    ui32_t data_c0 = (bytes[100]<<8) | bytes[101];
    ui32_t data_c1 = (bytes[106]<<8) | bytes[107];

    ui32_t crc0 = 0;
    ui32_t crc1 = 0;

    if (len < 108) return 0;

    while (n >= 0) {

        if (n < 100 || (n > 101 && n < 106)) {
            if ((bytes[n]>>b) & 1) {
                crc0 ^= c0;
                crc1 ^= c1;
            }
        }

        if (c1 & 0x8000) {
            nx_c0 ^= poly0;
            nx_c1 ^= poly1;
        }
        nx_c0 <<= 1;
        nx_c1 <<= 1;
        if ( c1     & 0x8000) nx_c0 |= 1;
        if ((c1^c0) & 0x8000) nx_c1 |= 1;
        nx_c0 &= 0xFFFF;
        c0 = nx_c0;
        c1 = nx_c1;

        if (b < 7) b += 1;
        else {
            b = 0;
            if (n % 4 == 3) n -= 7;
            else            n += 1;
        }
    }

    crc0 ^= data_c0^0x5000;
    crc1 ^= data_c1^0x1DAD;

    if (crc1 == 0 && (crc0 & 0xF000) == 0) return 1;
    return 0;
}

static ui32_t crc32_802(ui8_t *msg, int len) {
    ui32_t poly32 = 0x04C11DB7;
    ui32_t rem = 0x0;
    ui32_t out = 0x63D60875;
    ui32_t crc = 0;
    int i, j;
    for (i = 0; i < len; i++) {
        rem ^= (msg[i] << 24);
        for (j = 0; j < 8; j++) {
            if (rem & (1 << 31)) {
                rem = (rem << 1) ^ poly32;
            }
            else {
                rem <<= 1;
            }
        }
    }
    return rem ^ out;
}

static ui32_t u4be(ui8_t *bytes) {
    ui32_t val = 0;
    int i;
    val = 0;
    for (i = 0; i < 4; i++) {
        val |= bytes[i] << (8*(3-i));
    }
    return val;
}
static i32_t i4be(ui8_t *bytes) {
    i32_t val = 0;
    int i;
    val = 0;
    for (i = 0; i < 4; i++) {
        val |= bytes[i] << (8*(3-i));
    }
    return val;
}
static ui16_t u2be(ui8_t *bytes) {
    ui16_t val = (bytes[0]<<8) | bytes[1];
    return val;
}

#define pos_SN        0x00
#define pos_GPStime   0x04
#define pos_GPSlat    0x08
#define pos_GPSlon    0x0C
#define pos_GPSalt    0x10
#define pos_PTU_T     0x1C
#define pos_PTU_RH    0x20
#define pos_PTU_Trh   0x24
#define pos_STATUS    0x2A
#define pos_F8        0x52
#define pos_CNT11     0x5E

#define pos_CRC32CONT 0x34

static int crc32ok_cont(ui8_t *bytes) {
    ui8_t m4[pos_CRC32CONT] = {0};
    ui32_t crc32dat = u4be(bytes+pos_CRC32CONT);
    ui32_t crc32val = 0;
    int i, j;
    for (i = 0; i < pos_CRC32CONT/4; i++) {
        for (j = 0; j < 4; j++) m4[4*i+j] = bytes[4*i+3-j];
    }
    crc32val = crc32_802(m4, pos_CRC32CONT);
    return crc32val == crc32dat;
}

static int get_SN(gpx_t *gpx) {
    gpx->SNu32 = u4be(gpx->frame+pos_SN);
    return 0;
}

static int get_GPS(gpx_t *gpx) {
    int val;
    int valdeg;
    float valmin;

    val = i4be(gpx->frame+pos_GPStime);
    gpx->timems = val;
    gpx->sek = (val%100000)/1e3;
    val /= 1000;
    val /= 100;
    gpx->min = val % 100;
    val /= 100;
    gpx->std = val % 100;

    val = i4be(gpx->frame+pos_GPSlat);
    valdeg = val/1e6;
    valmin = (val/1e6-valdeg)*100.0/60.0;
    gpx->lat = (float)valdeg+valmin;

    val = i4be(gpx->frame+pos_GPSlon);
    valdeg = val/1e6;
    valmin = (val/1e6-valdeg)*100.0/60.0;
    gpx->lon = (float)valdeg+valmin;

    val = i4be(gpx->frame+pos_GPSalt);
    gpx->alt = val / 1e1;

    if (gpx->timems < 0.0 || gpx->timems > 235959999) return -1;
    if (gpx->lat <  -90.0 || gpx->lat >  90.0) return -2;
    if (gpx->lon < -180.0 || gpx->lon > 180.0) return -2;
    if (gpx->alt < -400.0 || gpx->alt > 60000.0) return -2;

    return 0;
}

static float vaporSatP(float Tc) {
    double T = Tc + 273.15f;

    double p = expf(-5800.2206 / T
                    +1.3914993
                    +6.5459673 * log(T)
                    -4.8640239e-2 * T
                    +4.1764768e-5 * T*T
                    -1.4452093e-8 * T*T*T
                   );

    return (float)p;
}

static int get_PTU(gpx_t *gpx) {
    int val = 0;
    float *f = (float*)&val;
    float rh = -1.0f;
    int count_1e9 = 0;

    val = i4be(gpx->frame + pos_PTU_T);
    if (*f > -120.0f && *f < 80.0f)  gpx->T = *f;
    else gpx->T = -273.15f;
    if (val == 0x4E6E6B28) {
        gpx->T = -273.15f;
        count_1e9 += 1;
    }

    val = i4be(gpx->frame + pos_PTU_RH);
    if      (*f <   0.0f)  gpx->_RH =   0.0f;
    else if (*f > 100.0f)  gpx->_RH = 100.0f;
    else gpx->_RH = *f;
    if (val == 0x4E6E6B28) {
        gpx->_RH = -1.0f;
        count_1e9 += 1;
    }

    val = i4be(gpx->frame + pos_PTU_Trh);
    if (*f > -120.0f && *f < 80.0f)  gpx->Trh = *f;
    else gpx->Trh = -273.15f;
    if (val == 0x4E6E6B28)  {
        gpx->Trh = -273.15f;
        count_1e9 += 1;
    }

    if (gpx->T > -273.0f && gpx->Trh > -273.0f) {
        rh = gpx->_RH * vaporSatP(gpx->Trh)/vaporSatP(gpx->T);
        if (rh < 0.0f) rh = 0.0f;
        if (rh > 100.0f) rh = 100.0f;
    }
    else {
    }
    gpx->RH = rh;

    return count_1e9;
}

static int reset_gpx(gpx_t *gpx) {
    gpx->SNu32 = 0;
    gpx->timems = 0;
    gpx->std = 0;
    gpx->min = 0;
    gpx->sek = 0.0f;
    gpx->lat = 0.0;
    gpx->lon = 0.0;
    gpx->alt = 0.0;
    gpx->T = -273.15f;
    gpx->Trh = -273.15f;
    gpx->_RH = -1.0f;
    gpx->RH = -1.0f;
    gpx->status = 0;
    return 0;
}

static int print_position(gpx_t *gpx, int len, int ecc_frm, int ecc_tlm, int ecc_std) {

    int prnGPS = 0,
        prnPTU = 0,
        prnSTS = 0;
    int ptu1e9 = 0;
    int tp_err = 0;
    int frm_ok = 0,
        crc_ok = 0,
        std_ok = 0;
    int rs_type = 54;

    crc_ok = crc32ok(gpx->frame, len);
    frm_ok = (ecc_frm >= 0  &&  len > pos_F8);

    reset_gpx(gpx);

    if (len > pos_GPSalt+4)
    {
        get_SN(gpx);
        tp_err = get_GPS(gpx);
        if (tp_err == 0) prnGPS = 1;
        else frm_ok = 0;
    }
    if (len > pos_PTU_Trh+4)
    {
        ptu1e9 = get_PTU(gpx);
        prnPTU = 1;
    }
    if (len > pos_STATUS+2) {
        gpx->status = u2be(gpx->frame + pos_STATUS);
        prnSTS = 1;
    }
    if (frm_ok) {
        int pos;
        int sum = 0;
        for (pos = pos_STATUS+2; pos < pos_F8; pos++) {
            sum += gpx->frame[pos];
        }
        if (sum == 0 && (gpx->status&0xF0F)==0 && ptu1e9 == 3) rs_type = 50;
    }

    if ( prnGPS && !gpx->option.slt )
    {
        fprintf(stdout, " (%d) ", gpx->SNu32);

        fprintf(stdout, " %02d:%02d:%06.3f ", gpx->std, gpx->min, gpx->sek);
        fprintf(stdout, " lat: %.5f ", gpx->lat);
        fprintf(stdout, " lon: %.5f ", gpx->lon);
        fprintf(stdout, " alt: %.1f ", gpx->alt);

        if (gpx->option.ptu && prnPTU) {
            fprintf(stdout, " ");
            if (gpx->T > -273.0f)  fprintf(stdout, " T=%.1fC ", gpx->T);
            if (gpx->option.vbs) {
                if (gpx->_RH > -0.5f)   fprintf(stdout, " _RH=%.0f%% ", gpx->_RH);
                if (gpx->Trh > -273.0f) fprintf(stdout, " _Trh=%.1fC ", gpx->Trh);
            }
            if (gpx->RH > -0.5f)   fprintf(stdout, " RH=%.0f%% ", gpx->RH);
        }

        if ( crc_ok ) fprintf(stdout, " [OK]");
        else {
            crc_ok = crc32ok_cont(gpx->frame);
            if ( crc_ok ) fprintf(stdout, " [ok]");
            else if ( ecc_std == 0 ) {
                fprintf(stdout, " [oo]");
                std_ok = 1;
            }
            else if (gpx->frame[pos_F8] == 0xF8) fprintf(stdout, " [NO]");
            else fprintf(stdout, " [no]");
        }

        if (gpx->option.vbs && prnSTS) {
            fprintf(stdout, "  [%04X] ", gpx->status);
        }

        if (gpx->option.ecc && ecc_frm != 0) {
            fprintf(stdout, " #  (%d)", ecc_frm);
            if (gpx->option.vbs) fprintf(stdout, " [%d]", ecc_tlm);
        }

        fprintf(stdout, "\n");
    }

    if (gpx->option.jsn && frm_ok && (crc_ok || std_ok) && (gpx->status&0x30)==0x30) {
        static int    velref_valid = 0;
        static double velref_t = 0, velref_lat = 0, velref_lon = 0, velref_alt = 0;
        static unsigned velref_sn = 0;
        int    vel_valid = 0;
        double vH = 0, vD = 0, vV = 0;
        double t_now = gpx->std*3600.0 + gpx->min*60.0 + gpx->sek;

        if (velref_valid && velref_sn == gpx->SNu32) {
            double dt = t_now - velref_t;
            if (dt < 0) dt += 86400.0;
            if (dt >= 0.8 && dt <= 30.0) {
                const double Rearth = 6371000.0;
                double dlat = (gpx->lat - velref_lat) * M_PI/180.0;
                double dlon = (gpx->lon - velref_lon) * M_PI/180.0;
                double mlat = (gpx->lat + velref_lat)*0.5 * M_PI/180.0;
                double dN = dlat * Rearth;
                double dE = dlon * cos(mlat) * Rearth;
                vH = sqrt(dN*dN + dE*dE) / dt;
                vD = atan2(dE, dN) * 180.0/M_PI;
                if (vD < 0) vD += 360.0;
                vV = (gpx->alt - velref_alt) / dt;
                if (vH < 300.0 && vV > -200.0 && vV < 200.0) vel_valid = 1;
            }
        }
        if (gpx->lat > -90.0 && gpx->lat < 90.0 && gpx->lon > -180.0 && gpx->lon < 180.0) {
            velref_valid = 1;
            velref_sn  = gpx->SNu32;
            velref_t   = t_now;
            velref_lat = gpx->lat;
            velref_lon = gpx->lon;
            velref_alt = gpx->alt;
        }

        char *ver_jsn = NULL;
        char *subtype = (rs_type == 54) ? "IMET54" : "IMET50";
        unsigned long count_day = (unsigned long)(gpx->std*3600 + gpx->min*60 + gpx->sek+0.5);
        fprintf(stdout, "{ \"type\": \"%s\"", "IMET5");
        fprintf(stdout, ", \"frame\": %lu", count_day);
        fprintf(stdout, ", \"id\": \"IMET5-%u\", \"datetime\": \"%02d:%02d:%06.3fZ\", \"lat\": %.5f, \"lon\": %.5f, \"alt\": %.5f",
                gpx->SNu32, gpx->std, gpx->min, gpx->sek, gpx->lat, gpx->lon, gpx->alt);
        if (vel_valid) {
            fprintf(stdout, ", \"vel_h\": %.5f, \"heading\": %.5f, \"vel_v\": %.5f", vH, vD, vV);
        }
        if (gpx->option.ptu) {
            if (gpx->T > -273.0f) {
                fprintf(stdout, ", \"temp\": %.1f",  gpx->T );
            }
            if (gpx->RH > -0.5f) {
                fprintf(stdout, ", \"humidity\": %.1f",  gpx->RH );
            }
        }
        fprintf(stdout, ", \"subtype\": \"%s\"", subtype);
        if (gpx->jsn_freq > 0) {
            fprintf(stdout, ", \"freq\": %d", gpx->jsn_freq );
        }

        fprintf(stdout, ", \"ref_datetime\": \"%s\"", "UTC" );
        fprintf(stdout, ", \"ref_position\": \"%s\"", "MSL" );

        #ifdef VER_JSN_STR
            ver_jsn = VER_JSN_STR;
        #endif
        if (ver_jsn && *ver_jsn != '\0') fprintf(stdout, ", \"version\": \"%s\"", ver_jsn);
        fprintf(stdout, " }\n");
        fprintf(stdout, "\n");
    }

    return 0;
}

static void print_frame(gpx_t *gpx, int len, int b2B) {
    int i, j;
    int ecc_frm = 0, ecc_gps = 0, ecc_std = 0;
    int ecc_tlm = 0;
    ui8_t bits8n1[BITFRAME_LEN+10];
    ui8_t bits[BITFRAME_LEN];
    ui8_t nib[FRAME_LEN];
    ui8_t ec[FRAME_LEN];
    ui32_t ofs = 3*8;

    if (b2B)
    {
        for (i = len; i < BITFRAME_LEN; i++) gpx->frame_bits[i] = 0;

        memset(bits8n1, 0, BITFRAME_LEN+10);
        memset(bits, 0, BITFRAME_LEN);

        de8n1(gpx->frame_bits, bits8n1, len);
        len = (8*len)/10;

        len -= ofs;
        j = deinter64(bits8n1+ofs, bits, len);
        len -= j;

        for (j = 0; j < len/8; j++) ec[j] = hamming(gpx->option.ecc, bits+8*j, nib+j);

        for (j = 0; j < len/16; j++) gpx->frame[j] = (nib[2*j]<<4) | (nib[2*j+1] & 0xF);

        ecc_frm = 0;
        ecc_gps = 0;
        ecc_tlm = 0;
        ecc_std = 0;
        for (j = 0; j < 2*pos_CRC32CONT; j++) {
            ecc_frm += ec[j];
            if (ec[j] > 0x10) ecc_frm = -1;
            if (j < 2*(pos_GPSalt+4)) ecc_gps = ecc_frm;
            if (j < 2*(pos_STATUS+2)) ecc_tlm = ecc_frm;
            if (j < 2*pos_CRC32CONT)  ecc_std = ecc_frm;
            if (ecc_frm < 0) break;
        }
        if (j < 2*pos_CRC32CONT) ecc_std = -1;
    }
    else {
        ecc_frm = -2;
        ecc_gps = ecc_frm;
    }

    if (gpx->option.raw)
    {
        int crc_ok = crc32ok(gpx->frame, len/16);

        for (i = 0; i < len/16; i++) {
            fprintf(stdout, "%02X", gpx->frame[i]);
            if (gpx->option.raw > 1)
            {
                fprintf(stdout, " ");
                if (gpx->option.raw == 4 && i % 4 == 3) fprintf(stdout, " ");
            }
        }

        if ( crc_ok ) fprintf(stdout, " [OK]");
        else {
            crc_ok = crc32ok_cont(gpx->frame);
            if ( crc_ok ) fprintf(stdout, " [ok]");
            else if ( ecc_std == 0 ) {
                fprintf(stdout, " [oo]");
            }
            else if (gpx->frame[pos_F8] == 0xF8) fprintf(stdout, " [NO]");
            else fprintf(stdout, " [no]");
        }
        if (gpx->option.ecc && ecc_frm != 0) {
            fprintf(stdout, " # (%d)", ecc_frm);
            fprintf(stdout, " [%d]", ecc_tlm);
        }
        fprintf(stdout, "\n");

        if (gpx->option.slt  ) {
            print_position(gpx, len/16, ecc_frm, ecc_tlm, ecc_std);
        }
    }
    else
    {
        print_position(gpx, len/16, ecc_frm, ecc_tlm, ecc_std);
    }
}

int main(int argc, char *argv[]) {

    int option_min = 0;
    int option_iq = 0;
    int option_iqdc = 0;
    int option_lp = 0;
    int option_dc = 0;
    int option_noLUT = 0;
    int option_softin = 0;
    int option_pcmraw = 0;
    int wavloaded = 0;
    int sel_wavch = 0;
    int rawhex = 0;
    int cfreq = -1;

    float baudrate = -1;

    FILE *fp;
    char *fpname = NULL;

    int k;

    int bitpos = 0,
        pos = 0;
    int bit;
    int bitQ;
    hsbit_t hsbit, hsbit1;

    int header_found = 0;

    float thres = 0.7;
    float _mv = 0.0;

    float lpIQ_bw = 7.4e3;

    int symlen = 1;
    int bitofs = 1;
    int shift = 0;

    pcm_t pcm = {0};
    dsp_t dsp = {0};

    gpx_t gpx = {0};

    hdb_t hdb = {0};

#ifdef CYGWIN
    _setmode(fileno(stdin), _O_BINARY);
#endif
    setbuf(stdout, NULL);

    fpname = argv[0];
    ++argv;
    while ((*argv) && (!wavloaded)) {
        if      ( (strcmp(*argv, "-h") == 0) || (strcmp(*argv, "--help") == 0) ) {
            fprintf(stderr, "%s [options] audio.wav\n", fpname);
            fprintf(stderr, "  options:\n");
            fprintf(stderr, "       -v, -vx, -vv  (info, aux, info/conf)\n");
            fprintf(stderr, "       -r, --raw\n");
            fprintf(stderr, "       -i, --invert\n");
            fprintf(stderr, "       --ths <x>    (peak threshold; default=%.1f)\n", thres);
            fprintf(stderr, "       --iq0,2,3    (IQ data)\n");
            return 0;
        }
        else if ( (strcmp(*argv, "-v") == 0) || (strcmp(*argv, "--verbose") == 0) ) {
            gpx.option.vbs = 1;
        }
        else if ( (strcmp(*argv, "-r") == 0) || (strcmp(*argv, "--raw") == 0) ) {
            gpx.option.raw = 1;
        }
        else if ( (strcmp(*argv, "-r4") == 0) ) {
            gpx.option.raw = 4;
        }
        else if ( (strcmp(*argv, "-i") == 0) || (strcmp(*argv, "--invert") == 0) ) {
            gpx.option.inv = 1;
        }
        else if   (strcmp(*argv, "--ecc" ) == 0) { gpx.option.ecc = 1; }
        else if   (strcmp(*argv, "--sat") == 0) { gpx.option.sat = 1; }
        else if   (strcmp(*argv, "--ptu" ) == 0) { gpx.option.ptu = 1; }
        else if   (strcmp(*argv, "--silent") == 0) { gpx.option.slt = 1; }
        else if   (strcmp(*argv, "--ch2") == 0) { sel_wavch = 1; }
        else if   (strcmp(*argv, "--auto") == 0) { gpx.option.aut = 1; }
        else if   (strcmp(*argv, "--softin") == 0)  { option_softin = 1; }
        else if   (strcmp(*argv, "--softinv") == 0) { option_softin = 2; }
        else if   (strcmp(*argv, "--ths") == 0) {
            ++argv;
            if (*argv) {
                thres = atof(*argv);
            }
            else return -1;
        }
        else if ( (strcmp(*argv, "-d") == 0) ) {
            ++argv;
            if (*argv) {
                shift = atoi(*argv);
                if (shift >  4) shift =  4;
                if (shift < -4) shift = -4;
            }
            else return -1;
        }
        else if ( (strcmp(*argv, "--br") == 0) ) {
            ++argv;
            if (*argv) {
                baudrate = atof(*argv);
                if (baudrate < 4600 || baudrate > 5000) baudrate = BAUD_RATE;
            }
            else return -1;
        }
        else if   (strcmp(*argv, "--iq0") == 0) { option_iq = 1; }
        else if   (strcmp(*argv, "--iq2") == 0) { option_iq = 2; }
        else if   (strcmp(*argv, "--iq3") == 0) { option_iq = 3; }
        else if   (strcmp(*argv, "--iqdc") == 0) { option_iqdc = 1; }
        else if   (strcmp(*argv, "--IQ") == 0) {
            double fq = 0.0;
            ++argv;
            if (*argv) fq = atof(*argv);
            else return -1;
            if (fq < -0.5) fq = -0.5;
            if (fq >  0.5) fq =  0.5;
            dsp.xlt_fq = -fq;
            option_iq = 5;
        }
        else if   (strcmp(*argv, "--lpIQ") == 0) { option_lp |= LP_IQ; }
        else if   (strcmp(*argv, "--lpbw") == 0) {
            double bw = 0.0;
            ++argv;
            if (*argv) bw = atof(*argv);
            else return -1;
            if (bw > 4.6 && bw < 24.0) lpIQ_bw = bw*1e3;
            option_lp |= LP_IQ;
        }
        else if   (strcmp(*argv, "--lpFM") == 0) { option_lp |= LP_FM; }
        else if   (strcmp(*argv, "--dc") == 0) { option_dc = 1; }
        else if   (strcmp(*argv, "--noLUT") == 0) { option_noLUT = 1; }
        else if   (strcmp(*argv, "--min") == 0) {
            option_min = 1;
        }
        else if   (strcmp(*argv, "--json") == 0) {
            gpx.option.jsn = 1;
            gpx.option.ecc = 1;
        }
        else if   (strcmp(*argv, "--jsn_cfq") == 0) {
            int frq = -1;
            ++argv;
            if (*argv) frq = atoi(*argv); else return -1;
            if (frq < 300000000) frq = -1;
            cfreq = frq;
        }
        else if   (strcmp(*argv, "--rawhex") == 0) { rawhex = 2; }
        else if (strcmp(*argv, "-") == 0) {
            int sample_rate = 0, bits_sample = 0, channels = 0;
            ++argv;
            if (*argv) sample_rate = atoi(*argv); else return -1;
            ++argv;
            if (*argv) bits_sample = atoi(*argv); else return -1;
            channels = 2;
            if (sample_rate < 1 || (bits_sample != 8 && bits_sample != 16 && bits_sample != 32)) {
                fprintf(stderr, "- <sr> <bs>\n");
                return -1;
            }
            pcm.sr  = sample_rate;
            pcm.bps = bits_sample;
            pcm.nch = channels;
            option_pcmraw = 1;
        }
        else {
            fp = fopen(*argv, "rb");
            if (fp == NULL) {
                fprintf(stderr, "error: open %s\n", *argv);
                return -1;
            }
            wavloaded = 1;
        }
        ++argv;
    }
    if (!wavloaded) fp = stdin;

    if (option_iq == 5 && option_dc) option_lp |= LP_FM;

    if (option_noLUT && option_iq == 5) dsp.opt_nolut = 1; else dsp.opt_nolut = 0;

    if (gpx.option.raw && gpx.option.jsn) gpx.option.slt = 1;

    if (cfreq > 0) gpx.jsn_freq = (cfreq+500)/1000;

    #ifdef EXT_FSK
    if (!option_softin) {
        option_softin = 1;
        fprintf(stderr, "reading float32 soft symbols\n");
    }
    #endif

    if (!rawhex) {

        if (!option_softin) {

            if (option_iq == 0 && option_pcmraw) {
                fclose(fp);
                fprintf(stderr, "error: raw data not IQ\n");
                return -1;
            }
            if (option_iq) sel_wavch = 0;

            pcm.sel_ch = sel_wavch;
            if (option_pcmraw == 0) {
                k = read_wav_header(&pcm, fp);
                if ( k < 0 ) {
                    fclose(fp);
                    fprintf(stderr, "error: wav header\n");
                    return -1;
                }
            }

            if (cfreq > 0) {
                int fq_kHz = (cfreq - dsp.xlt_fq*pcm.sr + 500)/1e3;
                gpx.jsn_freq = fq_kHz;
            }

            symlen = 1;

            dsp.fp = fp;
            dsp.sr = pcm.sr;
            dsp.bps = pcm.bps;
            dsp.nch = pcm.nch;
            dsp.ch = pcm.sel_ch;
            dsp.br = (float)BAUD_RATE;
            dsp.sps = (float)dsp.sr/dsp.br;
            dsp.symlen = symlen;
            dsp.symhd  = symlen;
            dsp._spb = dsp.sps*symlen;
            dsp.hdr = imet54_header;
            dsp.hdrlen = strlen(imet54_header);
            dsp.BT = 1.0;
            dsp.h = 0.8;
            dsp.opt_iq = option_iq;
            dsp.opt_iqdc = option_iqdc;
            dsp.opt_lp = option_lp;
            dsp.lpIQ_bw = lpIQ_bw;
            dsp.lpFM_bw = 6e3;
            dsp.opt_dc = option_dc;
            dsp.opt_IFmin = option_min;

            if ( dsp.sps < 5 ) {
                fprintf(stderr, "note: sample rate low (%.1f sps)\n", dsp.sps);
            }

            if (baudrate > 0) {
                dsp.br = (float)baudrate;
                dsp.sps = (float)dsp.sr/dsp.br;
                fprintf(stderr, "sps corr: %.4f\n", dsp.sps);
            }

            k = init_buffers(&dsp);
            if ( k < 0 ) {
                fprintf(stderr, "error: init buffers\n");
                return -1;
            }

            bitofs += shift;
        }
        else {
            hdb.hdr = imet54_header;
            hdb.len = strlen(imet54_header);
            hdb.bufpos = -1;
            hdb.buf = NULL;
            hdb.ths = 0.8;
            hdb.sbuf = calloc(hdb.len, sizeof(float));
            if (hdb.sbuf == NULL) {
                fprintf(stderr, "error: malloc\n");
                return -1;
            }
        }

        while ( 1 )
        {
            if (option_softin) {
                header_found = find_softbinhead(fp, &hdb, &_mv, option_softin == 2);
            }
            else {
                header_found = find_header(&dsp, thres, 4, bitofs, dsp.opt_dc);
                _mv = dsp.mv;
            }
            if (header_found == EOF) break;

            if (_mv *(0.5-gpx.option.inv) < 0) {
                if (gpx.option.aut == 0) header_found = 0;
                else gpx.option.inv ^= 0x1;
            }

            if (header_found)
            {
                bitpos = 0;
                pos = 0;

                while ( pos < BITFRAME_LEN )
                {
                    if (option_softin) {
                        float s = 0.0;
                        bitQ = f32soft_read(fp, &s, option_softin == 2);
                        if (bitQ != EOF) {
                            bit = (s>=0.0);
                            hsbit.hb = bit;
                            hsbit.sb = s;
                        }
                    }
                    else {
                        float bl = -1;
                        if (option_iq > 2) bl = 2.0;
                        bitQ = read_softbit2p(&dsp, &hsbit, 0, bitofs, bitpos, bl, 0, &hsbit1);
                        bit = hsbit.hb;
                    }
                    if ( bitQ == EOF ) break;

                    if (gpx.option.inv) {
                        hsbit.hb ^= 1;
                        hsbit.sb = -hsbit.sb;
                        bit ^= 1;
                    }

                    gpx.frame_bits[pos] = hsbit.hb & 1;

                    bitpos += 1;
                    pos++;
                }

                print_frame(&gpx, pos, 1);
                if (pos < BITFRAME_LEN) break;
                header_found = 0;

                while ( 0 && bitpos < 4*BITFRAME_LEN/3 ) {
                    if (option_softin) {
                        float s = 0.0;
                        bitQ = f32soft_read(fp, &s, option_softin == 2);
                    }
                    else {
                        bitQ = read_slbit(&dsp, &bit, 0, bitofs, bitpos, -1, 0);
                    }
                    if (bitQ == EOF) break;
                    bitpos++;
                }

            }
        }

        if (!option_softin) free_buffers(&dsp);
        else {
            if (hdb.buf) { free(hdb.buf); hdb.buf = NULL; }
        }
    }
    else
    {
        char buffer_rawhex[2*FRAME_LEN+12];
        char *pbuf = NULL, *buf_sp = NULL;
        ui8_t frmbyte;
        int frameofs = 0, len, i;

        while (1 > 0) {

            pbuf = fgets(buffer_rawhex, 2*FRAME_LEN+12, fp);
            if (pbuf == NULL) break;
            buffer_rawhex[2*FRAME_LEN] = '\0';
            buf_sp = strchr(buffer_rawhex, ' ');
            if (buf_sp != NULL && buf_sp-buffer_rawhex < 2*FRAME_LEN) {
                buffer_rawhex[buf_sp-buffer_rawhex] = '\0';
            }
            len = strlen(buffer_rawhex) / 2;
            if (len > 20) {
                for (i = 0; i < len; i++) {
                    sscanf(buffer_rawhex+2*i, "%2hhx", &frmbyte);
                    gpx.frame[frameofs+i] = frmbyte;
                }
                print_frame(&gpx, len*16, 0);
            }
        }
    }

    fclose(fp);

    return 0;
}
