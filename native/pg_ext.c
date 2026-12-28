/* aura-pg native part (aura_ext ABI 1): binary DataRow batch decode.
 *
 * Exports (owner prefix "aura-pg"):
 *   decode_rows (Bytes Int Bytes Any) -> Vector
 *     (decode_rows buf off oids null) decodes the run of complete DataRow
 *     ('D') messages in buf starting at byte off, every column in binary
 *     format. oids is the column type OIDs packed as big-endian u32s; null
 *     is the value stored for SQL NULL (the Aura symbol 'null). Returns
 *     #(rows next-off): rows is a list of rows, each a list of column
 *     values, oldest first; next-off is the offset of the first message
 *     that is not a complete DataRow (an incomplete one, or another type).
 *   supported   (Int) -> Int   1 when decode_rows handles the type OID
 *
 * Values are the same as aura-pg/decode's pg-decode-binary: bool → #t/#f;
 * int2/int4/oid → integer; int8 → integer within ±2^61, float beyond;
 * float4/float8 → float; text/varchar/name/bpchar/json → string; jsonb →
 * string without the version byte; bytea → bytes; date → "YYYY-MM-DD";
 * timestamp → "YYYY-MM-DD HH:MM:SS[.ffffff]" (trailing zeros trimmed);
 * timestamptz → the same + "+00"; uuid → canonical text; one-dimensional
 * int4[]/int8[]/float4[]/float8[] → vector. pgvector `vector` (int16 dim,
 * int16 unused 0, then dim big-endian float32s) decodes the same way once
 * set_vector_oid has registered that database's OID: the floats land in the
 * typed-cell float arena and make_rows_typed builds the vector in one host
 * call, the same path as float4[] with no NULLs. A malformed row or an
 * unsupported OID returns an error value; the caller falls back to Aura.
 *
 *   set_vector_oid (Int) -> Int
 *     remember a pg_type OID that decode_rows should treat as pgvector.
 *     Several OIDs can be registered (different databases). Not pure.
 *
 *   cc -std=c11 -O2 -shared -fPIC -I <aura>/include -I <aura>/lib pg_ext.c -o libaura_pg_ext.so
 */
#define _POSIX_C_SOURCE 200809L
#include "aura_ext.h"

#include <errno.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const uint32_t aura_ext_abi = AURA_EXT_ABI;
const uint32_t aura_ext_value_abi = AURA_VALUE_ABI;
static const aura_host_api* g_host;

enum { MAX_COLS = 1600 }; /* PostgreSQL's column limit */

static uint32_t rd_u32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static int32_t rd_s32(const uint8_t* p) { return (int32_t)rd_u32(p); }
static int16_t rd_s16(const uint8_t* p) { return (int16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]); }
static int64_t rd_s64(const uint8_t* p) { return (int64_t)(((uint64_t)rd_u32(p) << 32) | (uint64_t)rd_u32(p + 4)); }
static float rd_f32(const uint8_t* p) {
    uint32_t w = rd_u32(p);
    float f;
    memcpy(&f, &w, sizeof f);
    return f;
}
static double rd_f64(const uint8_t* p) {
    uint64_t w = ((uint64_t)rd_u32(p) << 32) | (uint64_t)rd_u32(p + 4);
    double d;
    memcpy(&d, &w, sizeof d);
    return d;
}

/* pg-decode-binary's s64: exact while the high word is in ±2^29. */
static aura_v int8_value(int64_t v) {
    const int64_t lim = (int64_t)1 << 61;
    if (v >= -lim && v < lim)
        return g_host->make_int(v);
    return g_host->make_float((double)v);
}

/* pgvector OIDs are assigned when the extension is created, so they are
 * not in the builtin switch. Empty unless set_vector_oid is called. */
enum { MAX_VECTOR_OIDS = 16 };
static uint32_t g_vector_oids[MAX_VECTOR_OIDS];
static int g_nvec;

static int is_vector_oid(uint32_t oid) {
    int i;
    for (i = 0; i < g_nvec; ++i)
        if (g_vector_oids[i] == oid)
            return 1;
    return 0;
}

static int is_supported(uint32_t oid) {
    if (g_nvec != 0 && is_vector_oid(oid))
        return 1;
    switch (oid) {
    case 16: case 17: case 19: case 20: case 21: case 23: case 25: case 26: case 114:
    case 700: case 701: case 1007: case 1016: case 1021: case 1022: case 1042: case 1043:
    case 1082: case 1114: case 1184: case 2950: case 3802:
        return 1;
    default:
        return 0;
    }
}

/* days since 1970-01-01 → y m d (Howard Hinnant's civil_from_days). */
static void civil(int64_t days, int64_t* y, int* m, int* d) {
    int64_t z = days + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = era * 400 + yoe + (*m <= 2 ? 1 : 0);
}

static int date_text(char* out, size_t cap, int64_t days_since_2000) {
    int64_t y;
    int m, d;
    civil(days_since_2000 + 10957, &y, &m, &d);
    if (y < 0 || y > 9999 || cap < 11) /* rare: keep printf's exact form */
        return snprintf(out, cap, "%04lld-%02d-%02d", (long long)y, m, d);
    /* hot path (one per date / timestamp column value): snprintf was ~1/5
     * of the whole decode */
    out[0] = (char)('0' + y / 1000);
    out[1] = (char)('0' + y / 100 % 10);
    out[2] = (char)('0' + y / 10 % 10);
    out[3] = (char)('0' + y % 10);
    out[4] = '-';
    out[5] = (char)('0' + m / 10);
    out[6] = (char)('0' + m % 10);
    out[7] = '-';
    out[8] = (char)('0' + d / 10);
    out[9] = (char)('0' + d % 10);
    out[10] = 0;
    return 10;
}

static void two(char* o, int v) {
    o[0] = (char)('0' + v / 10);
    o[1] = (char)('0' + v % 10);
}

static int timestamp_text(char* out, size_t cap, int64_t us) {
    const int64_t day_us = 86400000000LL;
    int64_t days = us / day_us;
    int64_t rest, secs, frac;
    int n;
    if (us % day_us < 0)
        days -= 1;
    rest = us - days * day_us;
    secs = rest / 1000000;
    frac = rest % 1000000;
    n = date_text(out, cap, days);
    if (n < 0 || (size_t)n >= cap)
        return -1;
    if ((size_t)n + 17 > cap)
        return -1;
    out[n] = ' ';
    two(out + n + 1, (int)(secs / 3600));
    out[n + 3] = ':';
    two(out + n + 4, (int)(secs % 3600 / 60));
    out[n + 6] = ':';
    two(out + n + 7, (int)(secs % 60));
    n += 9;
    if (frac != 0) {
        int k = 6, j;
        char f[6];
        for (j = 5; j >= 0; --j) {
            f[j] = (char)('0' + frac % 10);
            frac /= 10;
        }
        while (k > 1 && f[k - 1] == '0')
            --k;
        out[n++] = '.';
        for (j = 0; j < k; ++j)
            out[n++] = f[j];
    }
    out[n] = 0;
    return n;
}

static aura_v string_value(const uint8_t* p, size_t len) { return g_host->make_string((const char*)p, len); }

typedef struct decoder {
    aura_v null;
    const char* err;
} decoder;

static aura_v array_value(decoder* dc, const uint8_t* p, int32_t len, uint32_t oid) {
    int32_t ndim, n, k;
    size_t off = 20;
    aura_v* items;
    aura_v result;
    if (len < 12)
        return dc->err = "pg: bad binary array", 0;
    ndim = rd_s32(p);
    if (ndim == 0)
        return g_host->make_vector(0, 0);
    if (ndim > 1)
        return dc->err = "pg: binary decode supports one-dimensional arrays only", 0;
    if (len < 20)
        return dc->err = "pg: bad binary array", 0;
    n = rd_s32(p + 12);
    if (n < 0 || n > len)
        return dc->err = "pg: bad binary array", 0;
    items = malloc(sizeof *items * (size_t)(n > 0 ? n : 1));
    if (!items)
        return dc->err = "pg: out of memory", 0;
    for (k = 0; k < n; ++k) {
        int32_t el;
        if (off + 4 > (size_t)len)
            break;
        el = rd_s32(p + off);
        off += 4;
        if (el < 0) {
            items[k] = dc->null;
            continue;
        }
        if (off + (size_t)el > (size_t)len)
            break;
        switch (oid) {
        case 1007: items[k] = el == 4 ? g_host->make_int(rd_s32(p + off)) : 0; break;
        case 1016: items[k] = el == 8 ? int8_value(rd_s64(p + off)) : 0; break;
        case 1021: items[k] = el == 4 ? g_host->make_float((double)rd_f32(p + off)) : 0; break;
        default: items[k] = el == 8 ? g_host->make_float(rd_f64(p + off)) : 0; break;
        }
        if (items[k] == 0 && el != 0) {
            k = -1;
            break;
        }
        off += (size_t)el;
    }
    if (k != n) {
        free(items);
        return dc->err = "pg: bad binary array", 0;
    }
    result = g_host->make_vector(items, (size_t)n);
    free(items);
    return result;
}

/* pgvector binary: int16 dim, int16 unused=0, float32[dim] big-endian. */
static int vector_layout(const uint8_t* p, int32_t len, int* dim_out) {
    int dim, unused;
    if (len < 4)
        return 0;
    dim = rd_s16(p);
    unused = rd_s16(p + 2);
    if (unused != 0 || dim < 1 || dim > 16000)
        return 0;
    if ((size_t)len != 4u + (size_t)dim * 4u)
        return 0;
    *dim_out = dim;
    return 1;
}

static aura_v vector_value(decoder* dc, const uint8_t* p, int32_t len) {
    int dim, k;
    aura_v* items;
    aura_v result;
    if (!vector_layout(p, len, &dim))
        return dc->err = "pg: bad binary vector", 0;
    items = malloc(sizeof *items * (size_t)dim);
    if (!items)
        return dc->err = "pg: out of memory", 0;
    for (k = 0; k < dim; ++k)
        items[k] = g_host->make_float((double)rd_f32(p + 4 + 4 * (size_t)k));
    result = g_host->make_vector(items, (size_t)dim);
    free(items);
    return result;
}

static aura_v column_value(decoder* dc, uint32_t oid, const uint8_t* p, int32_t len) {
    char text[64];
    int n;
    /* g_nvec == 0 on the 10k×8 benchmark, so this does not run there. */
    if (g_nvec != 0 && is_vector_oid(oid))
        return vector_value(dc, p, len);
    switch (oid) {
    case 16:
        if (len != 1) break;
        return p[0] != 0 ? (aura_v)AURA_V_TRUE : (aura_v)AURA_V_FALSE;
    case 21:
        if (len != 2) break;
        return g_host->make_int(rd_s16(p));
    case 23:
        if (len != 4) break;
        return g_host->make_int(rd_s32(p));
    case 26:
        if (len != 4) break;
        return g_host->make_int((int64_t)rd_u32(p));
    case 20:
        if (len != 8) break;
        return int8_value(rd_s64(p));
    case 700:
        if (len != 4) break;
        return g_host->make_float((double)rd_f32(p));
    case 701:
        if (len != 8) break;
        return g_host->make_float(rd_f64(p));
    case 25: case 1043: case 19: case 1042: case 114:
        return string_value(p, (size_t)len);
    case 3802:
        if (len < 1) break;
        return string_value(p + 1, (size_t)len - 1);
    case 17:
        return g_host->make_bytes(p, (size_t)len);
    case 1082:
        if (len != 4) break;
        n = date_text(text, sizeof text, rd_s32(p));
        return string_value((const uint8_t*)text, (size_t)n);
    case 1114: case 1184:
        if (len != 8) break;
        n = timestamp_text(text, sizeof text, rd_s64(p));
        if (n < 0) break;
        if (oid == 1184 && (size_t)n + 3 < sizeof text) {
            memcpy(text + n, "+00", 3);
            n += 3;
        }
        return string_value((const uint8_t*)text, (size_t)n);
    case 2950: {
        static const char hex[] = "0123456789abcdef";
        int i, o = 0;
        if (len != 16) break;
        for (i = 0; i < 16; ++i) {
            if (i == 4 || i == 6 || i == 8 || i == 10)
                text[o++] = '-';
            text[o++] = hex[p[i] >> 4];
            text[o++] = hex[p[i] & 15];
        }
        return string_value((const uint8_t*)text, (size_t)o);
    }
    case 1007: case 1016: case 1021: case 1022:
        return array_value(dc, p, len, oid);
    default:
        dc->err = "pg: binary decode unsupported for type oid";
        return 0;
    }
    dc->err = "pg: bad binary column length";
    return 0;
}

static aura_v fail(const char* msg) { return g_host->make_error(msg); }

/* aura#5856 make_rows: every row pair minted in one host call. Compiled
 * only against a header that declares it; used only when the running host
 * fills it in (size check), else one make_list per row as before. */
#ifdef AURA_EXT_HAS_MAKE_ROWS
static int has_make_rows(void) {
    return g_host->size >= offsetof(aura_host_api, make_rows) + sizeof(void*) && g_host->make_rows != 0;
}
static aura_v make_rows_now(const aura_v* cells, size_t nrows, size_t ncols) {
    return g_host->make_rows(cells, nrows, ncols);
}
#else
static int has_make_rows(void) { return 0; }
static aura_v make_rows_now(const aura_v* cells, size_t nrows, size_t ncols) {
    (void)cells;
    (void)nrows;
    (void)ncols;
    return fail("pg: make_rows unavailable");
}
#endif

#ifdef AURA_EXT_HAS_MAKE_ROWS_TYPED
/* aura#5856 make_rows_typed: the decoder describes each cell in place and
 * the host mints every value and pair in bulk. Text and bytes cells point
 * into the receive buffer; formatted text (date, timestamp, uuid) and
 * float arrays go to small arenas, addressed by offset until the call. */
#define CELL_ARENA 0x100u

typedef struct typed_batch {
    int64_t day;      /* the day day_text holds (rows of one query mostly share days) */
    int day_len;      /* 0: empty */
    char day_text[16];
    aura_cell* cells;
    char* text;
    size_t text_len, text_cap;
    double* nums;
    size_t nums_len, nums_cap;
} typed_batch;

/* date_text through the batch's one-day cache. */
static int cached_date(typed_batch* tb, char* out, size_t cap, int64_t days) {
    if (tb->day_len <= 0 || tb->day != days) {
        int n = date_text(tb->day_text, sizeof tb->day_text, days);
        if (n < 0 || (size_t)n >= sizeof tb->day_text) {
            tb->day_len = 0; /* too long to cache: format in place */
            return date_text(out, cap, days);
        }
        tb->day = days;
        tb->day_len = n;
    }
    if ((size_t)tb->day_len >= cap)
        return -1;
    memcpy(out, tb->day_text, (size_t)tb->day_len + 1);
    return tb->day_len;
}

/* timestamp_text with the date part from the cache; same text. */
static int cached_timestamp(typed_batch* tb, char* out, size_t cap, int64_t us) {
    const int64_t day_us = 86400000000LL;
    int64_t days = us / day_us;
    int64_t rest, secs, frac;
    int n;
    if (us % day_us < 0)
        days -= 1;
    rest = us - days * day_us;
    secs = rest / 1000000;
    frac = rest % 1000000;
    n = cached_date(tb, out, cap, days);
    if (n < 0 || (size_t)n + 17 > cap)
        return -1;
    out[n] = ' ';
    two(out + n + 1, (int)(secs / 3600));
    out[n + 3] = ':';
    two(out + n + 4, (int)(secs % 3600 / 60));
    out[n + 6] = ':';
    two(out + n + 7, (int)(secs % 60));
    n += 9;
    if (frac != 0) {
        int k = 6, j;
        char f[6];
        for (j = 5; j >= 0; --j) {
            f[j] = (char)('0' + frac % 10);
            frac /= 10;
        }
        while (k > 1 && f[k - 1] == '0')
            --k;
        out[n++] = '.';
        for (j = 0; j < k; ++j)
            out[n++] = f[j];
    }
    out[n] = 0;
    return n;
}

static int has_make_rows_typed(void) {
    return g_host->size >= offsetof(aura_host_api, make_rows_typed) + sizeof(void*) &&
           g_host->make_rows_typed != 0;
}

/* Reserve n bytes at the arena tail and return them; the caller fills them.
 * Offsets, not pointers, go into cells: a later realloc moves the arena. */
static char* arena_reserve(typed_batch* tb, size_t n) {
    if (tb->text_len + n > tb->text_cap) {
        size_t cap = tb->text_cap ? tb->text_cap : 4096;
        char* grown;
        while (cap < tb->text_len + n)
            cap *= 2;
        grown = realloc(tb->text, cap);
        if (!grown)
            return NULL;
        tb->text = grown;
        tb->text_cap = cap;
    }
    return tb->text + tb->text_len;
}

static int arena_text(typed_batch* tb, aura_cell* cell, const char* p, size_t n) {
    if (tb->text_len + n > tb->text_cap) {
        size_t cap = tb->text_cap ? tb->text_cap : 4096;
        char* grown;
        while (cap < tb->text_len + n)
            cap *= 2;
        grown = realloc(tb->text, cap);
        if (!grown)
            return -1;
        tb->text = grown;
        tb->text_cap = cap;
    }
    memcpy(tb->text + tb->text_len, p, n);
    cell->kind = CELL_ARENA | AURA_CELL_STRING;
    cell->len = (uint32_t)n;
    cell->u.i = (int64_t)tb->text_len;
    tb->text_len += n;
    return 0;
}

/* pgvector binary into the float arena (one bulk vector, no per-element
 * make_float). 1 ok, 0 malformed, -1 out of memory. */
static int arena_vector(typed_batch* tb, aura_cell* cell, const uint8_t* p, int32_t len) {
    int dim, k;
    if (!vector_layout(p, len, &dim))
        return 0;
    if (tb->nums_len + (size_t)dim > tb->nums_cap) {
        size_t cap = tb->nums_cap ? tb->nums_cap : 1024;
        double* grown;
        while (cap < tb->nums_len + (size_t)dim)
            cap *= 2;
        grown = realloc(tb->nums, cap * sizeof *grown);
        if (!grown)
            return -1;
        tb->nums = grown;
        tb->nums_cap = cap;
    }
    for (k = 0; k < dim; ++k)
        tb->nums[tb->nums_len + (size_t)k] = (double)rd_f32(p + 4 + 4 * (size_t)k);
    cell->kind = CELL_ARENA | AURA_CELL_FLOATS;
    cell->len = (uint32_t)dim;
    cell->u.i = (int64_t)tb->nums_len;
    tb->nums_len += (size_t)dim;
    return 1;
}

/* float4[] / float8[] without NULLs as a FLOATS cell; 1 when it applies. */
static int arena_floats(typed_batch* tb, aura_cell* cell, const uint8_t* p, int32_t len, uint32_t oid) {
    int32_t ndim, n, k;
    size_t off = 20, el_len = oid == 1021 ? 4 : 8;
    if (len < 12)
        return 0;
    ndim = rd_s32(p);
    if (ndim == 0) {
        cell->kind = CELL_ARENA | AURA_CELL_FLOATS;
        cell->len = 0;
        cell->u.i = (int64_t)tb->nums_len;
        return 1;
    }
    if (ndim != 1 || rd_s32(p + 4) != 0 || len < 20)
        return 0; /* NULLs or several dimensions: the generic path */
    n = rd_s32(p + 12);
    if (n < 0 || (size_t)len != off + (size_t)n * (4 + el_len))
        return 0;
    if (tb->nums_len + (size_t)n > tb->nums_cap) {
        size_t cap = tb->nums_cap ? tb->nums_cap : 1024;
        double* grown;
        while (cap < tb->nums_len + (size_t)n)
            cap *= 2;
        grown = realloc(tb->nums, cap * sizeof *grown);
        if (!grown)
            return -1;
        tb->nums = grown;
        tb->nums_cap = cap;
    }
    for (k = 0; k < n; ++k) {
        if (rd_s32(p + off) != (int32_t)el_len)
            return 0;
        off += 4;
        tb->nums[tb->nums_len + (size_t)k] = oid == 1021 ? (double)rd_f32(p + off) : rd_f64(p + off);
        off += el_len;
    }
    cell->kind = CELL_ARENA | AURA_CELL_FLOATS;
    cell->len = (uint32_t)n;
    cell->u.i = (int64_t)tb->nums_len;
    tb->nums_len += (size_t)n;
    return 1;
}

static void cell_int(aura_cell* cell, int64_t v) {
    cell->kind = AURA_CELL_INT;
    cell->len = 0;
    cell->u.i = v;
}

static void cell_float(aura_cell* cell, double v) {
    cell->kind = AURA_CELL_FLOAT;
    cell->len = 0;
    cell->u.f = v;
}

static void cell_data(aura_cell* cell, uint32_t kind, const uint8_t* p, size_t n) {
    cell->kind = kind;
    cell->len = (uint32_t)n;
    cell->u.p = p;
}

static void cell_value(aura_cell* cell, aura_v v) {
    cell->kind = AURA_CELL_VALUE;
    cell->len = 0;
    cell->u.v = v;
}

/* Out of line so column_cell's hot switch does not grow. 0, or -1. */
static int column_cell_vector(decoder* dc, typed_batch* tb, aura_cell* cell, uint32_t oid, const uint8_t* p,
                              int32_t len) {
    if (g_nvec != 0 && is_vector_oid(oid)) {
        int vr = arena_vector(tb, cell, p, len);
        if (vr < 0)
            return dc->err = "pg: out of memory", -1;
        if (vr == 0)
            return dc->err = "pg: bad binary vector", -1;
        return 0;
    }
    dc->err = "pg: binary decode unsupported for type oid";
    return -1;
}

/* Same values as column_value, as a typed cell. 0, or -1 with dc->err. */
static int column_cell(decoder* dc, typed_batch* tb, aura_cell* cell, uint32_t oid, const uint8_t* p,
                       int32_t len) {
    char text[64];
    int n, r;
    if ((size_t)len > 0xffffffffu)
        return dc->err = "pg: column too long", -1;
    switch (oid) {
    case 16:
        if (len != 1) break;
        cell_value(cell, p[0] != 0 ? (aura_v)AURA_V_TRUE : (aura_v)AURA_V_FALSE);
        return 0;
    case 21:
        if (len != 2) break;
        cell_int(cell, rd_s16(p));
        return 0;
    case 23:
        if (len != 4) break;
        cell_int(cell, rd_s32(p));
        return 0;
    case 26:
        if (len != 4) break;
        cell_int(cell, (int64_t)rd_u32(p));
        return 0;
    case 20:
        if (len != 8) break;
        cell_int(cell, rd_s64(p));
        return 0;
    case 700:
        if (len != 4) break;
        cell_float(cell, (double)rd_f32(p));
        return 0;
    case 701:
        if (len != 8) break;
        cell_float(cell, rd_f64(p));
        return 0;
    case 25: case 1043: case 19: case 1042: case 114:
        cell_data(cell, AURA_CELL_STRING, p, (size_t)len);
        return 0;
    case 3802:
        if (len < 1) break;
        cell_data(cell, AURA_CELL_STRING, p + 1, (size_t)len - 1);
        return 0;
    case 17:
        cell_data(cell, AURA_CELL_BYTES, p, (size_t)len);
        return 0;
    case 1082:
    case 1114: case 1184:
    case 2950:
        break; /* formatted below */
    case 1021: case 1022:
        r = arena_floats(tb, cell, p, len, oid);
        if (r < 0)
            return dc->err = "pg: out of memory", -1;
        if (r > 0)
            return 0;
        /* fall through */
    case 1007: case 1016: {
        aura_v v = array_value(dc, p, len, oid);
        if (dc->err)
            return -1;
        cell_value(cell, v);
        return 0;
    }
    default:
        /* Known OIDs never land here, so the benchmark's switch stays put.
         * pgvector is dynamic and only checked on this cold path. */
        return column_cell_vector(dc, tb, cell, oid, p, len);
    }
    switch (oid) {
    case 1082:
        if (len != 4) break;
        n = cached_date(tb, text, sizeof text, rd_s32(p));
        if (n < 0) break;
        return arena_text(tb, cell, text, (size_t)n) == 0 ? 0 : (dc->err = "pg: out of memory", -1);
    case 1114: case 1184: {
        size_t off = tb->text_len;
        char* dst;
        if (len != 8) break;
        dst = arena_reserve(tb, 32);
        if (!dst)
            return dc->err = "pg: out of memory", -1;
        n = cached_timestamp(tb, dst, 32, rd_s64(p));
        if (n < 0) break;
        if (oid == 1184) {
            if ((size_t)n + 3 > 32) break;
            memcpy(dst + n, "+00", 3);
            n += 3;
        }
        cell->kind = CELL_ARENA | AURA_CELL_STRING;
        cell->len = (uint32_t)n;
        cell->u.i = (int64_t)off;
        tb->text_len = off + (size_t)n;
        return 0;
    }
    case 2950: {
        static const char hex[] = "0123456789abcdef";
        int i, o = 0;
        if (len != 16) break;
        for (i = 0; i < 16; ++i) {
            if (i == 4 || i == 6 || i == 8 || i == 10)
                text[o++] = '-';
            text[o++] = hex[p[i] >> 4];
            text[o++] = hex[p[i] & 15];
        }
        return arena_text(tb, cell, text, (size_t)o) == 0 ? 0 : (dc->err = "pg: out of memory", -1);
    }
    default:
        break;
    }
    dc->err = "pg: bad binary column length";
    return -1;
}

static aura_v decode_rows_typed(const aura_bytes_view* buf, size_t pos, const uint32_t* oids, size_t ncols,
                                aura_v null) {
    typed_batch tb;
    size_t cap = 256, nrows = 0, i;
    decoder dc;
    aura_v out[2];
    const char* err = 0;
    memset(&tb, 0, sizeof tb);
    {
        /* Size the cell, text and float buffers from the complete DataRows
         * already in buf (a header walk), so the decode does not realloc. */
        size_t scan = pos, rows = 0, body = 0;
        while (scan + 5 <= buf->len && buf->data[scan] == 'D') {
            uint32_t mlen = rd_u32(buf->data + scan + 1);
            if (mlen < 6 || scan + 1 + (size_t)mlen > buf->len)
                break;
            ++rows;
            body += mlen;
            scan += 1 + (size_t)mlen;
        }
        if (rows > cap)
            cap = rows;
        tb.text_cap = 2 * body + 64;
        tb.text = malloc(tb.text_cap);
        /* float4[] is 8 wire bytes per double (length + value). pgvector is
         * 4. Only the vector case sizes for that; the 10k×8 bench has no
         * vector OID registered, so it keeps the old body/8 allocation. */
        {
            int vec_cols = 0;
            if (g_nvec != 0) {
                size_t ci;
                for (ci = 0; ci < ncols; ++ci)
                    if (is_vector_oid(oids[ci]))
                        vec_cols = 1;
            }
            tb.nums_cap = (vec_cols ? body / 4 : body / 8) + 16;
        }
        tb.nums = malloc(tb.nums_cap * sizeof *tb.nums);
        if (!tb.text || !tb.nums) {
            free(tb.text);
            free(tb.nums);
            return fail("pg: out of memory");
        }
    }
    tb.cells = malloc(sizeof *tb.cells * cap * ncols);
    if (!tb.cells) {
        free(tb.text);
        free(tb.nums);
        return fail("pg: out of memory");
    }
    dc.null = null;
    dc.err = 0;
    while (pos + 5 <= buf->len && buf->data[pos] == 'D') {
        uint32_t mlen = rd_u32(buf->data + pos + 1);
        const uint8_t* body = buf->data + pos + 5;
        size_t end, c;
        int16_t n;
        aura_cell* row;
        if (mlen < 6 || pos + 1 + (size_t)mlen > buf->len)
            break; /* incomplete: the caller reads more */
        end = pos + 1 + (size_t)mlen;
        n = rd_s16(body);
        if (n < 0 || (size_t)n != ncols) {
            err = "pg: DataRow column count does not match the RowDescription";
            break;
        }
        if (nrows == cap) {
            aura_cell* grown = realloc(tb.cells, sizeof *tb.cells * cap * 2 * ncols);
            if (!grown) {
                err = "pg: out of memory";
                break;
            }
            tb.cells = grown;
            cap *= 2;
        }
        row = tb.cells + nrows * ncols;
        c = pos + 7;
        for (i = 0; i < ncols; ++i) {
            int32_t len;
            if (c + 4 > end)
                break;
            len = rd_s32(buf->data + c);
            c += 4;
            if (len < 0) {
                cell_value(&row[i], null);
                continue;
            }
            if (c + (size_t)len > end)
                break;
            if (column_cell(&dc, &tb, &row[i], oids[i], buf->data + c, len) != 0)
                break;
            c += (size_t)len;
        }
        if (dc.err || i != ncols) {
            err = dc.err ? dc.err : "pg: malformed DataRow";
            break;
        }
        ++nrows;
        pos = end;
    }
    if (!err) {
        for (i = 0; i < nrows * ncols; ++i) {
            aura_cell* cell = &tb.cells[i];
            if (!(cell->kind & CELL_ARENA))
                continue;
            cell->kind &= ~CELL_ARENA;
            if (cell->kind == AURA_CELL_STRING)
                cell->u.p = tb.text + cell->u.i;
            else
                cell->u.p = tb.nums + cell->u.i;
        }
        out[0] = g_host->make_rows_typed(tb.cells, nrows, ncols);
    }
    free(tb.cells);
    free(tb.text);
    free(tb.nums);
    if (err)
        return fail(err);
    out[1] = g_host->make_int((int64_t)pos);
    return g_host->make_vector(out, 2);
}
#else
static int has_make_rows_typed(void) { return 0; }
static aura_v decode_rows_typed(const aura_bytes_view* buf, size_t pos, const uint32_t* oids, size_t ncols,
                                aura_v null) {
    (void)buf;
    (void)pos;
    (void)oids;
    (void)ncols;
    (void)null;
    return fail("pg: make_rows_typed unavailable");
}
#endif

static aura_v pg_decode_rows(const aura_v* args, size_t nargs) {
    aura_bytes_view buf, oidv;
    int64_t off = 0;
    size_t ncols, pos, cap = 256, nrows = 0;
    uint32_t* oids;
    aura_v* cols;
    aura_v* rows;
    aura_v out[2];
    decoder dc;
    size_t i;
    int use_rows;
    size_t stride;
    if (nargs != 4 || g_host->bytes_view(args[0], &buf) != 0 || g_host->as_int(args[1], &off) != 0 ||
        g_host->bytes_view(args[2], &oidv) != 0 || off < 0 || (size_t)off > buf.len || oidv.len % 4 != 0)
        return fail("pg: decode_rows expects buf off oids null");
    ncols = oidv.len / 4;
    if (ncols > MAX_COLS)
        return fail("pg: too many columns");
    oids = malloc(sizeof *oids * (ncols + 1));
    cols = malloc(sizeof *cols * (ncols + 1));
    use_rows = has_make_rows() && ncols > 0;
    stride = use_rows ? ncols : 1;
    rows = malloc(sizeof *rows * cap * stride);
    if (!oids || !cols || !rows) {
        free(oids);
        free(cols);
        free(rows);
        return fail("pg: out of memory");
    }
    for (i = 0; i < ncols; ++i) {
        oids[i] = rd_u32(oidv.data + 4 * i);
        if (!is_supported(oids[i])) {
            free(oids);
            free(cols);
            free(rows);
            return fail("pg: binary decode unsupported for type oid");
        }
    }
    if (ncols > 0 && has_make_rows_typed()) {
        aura_v result = decode_rows_typed(&buf, (size_t)off, oids, ncols, args[3]);
        free(oids);
        free(cols);
        free(rows);
        return result;
    }
    dc.null = args[3];
    dc.err = 0;
    pos = (size_t)off;
    while (pos + 5 <= buf.len && buf.data[pos] == 'D') {
        uint32_t mlen = rd_u32(buf.data + pos + 1);
        const uint8_t* body = buf.data + pos + 5;
        size_t end, c;
        int16_t n;
        if (mlen < 6 || pos + 1 + (size_t)mlen > buf.len)
            break; /* incomplete: the caller reads more */
        end = pos + 1 + (size_t)mlen;
        n = rd_s16(body);
        if (n < 0 || (size_t)n != ncols) {
            free(oids);
            free(cols);
            free(rows);
            return fail("pg: DataRow column count does not match the RowDescription");
        }
        c = pos + 7;
        for (i = 0; i < ncols; ++i) {
            int32_t len;
            if (c + 4 > end)
                break;
            len = rd_s32(buf.data + c);
            c += 4;
            if (len < 0) {
                cols[i] = dc.null;
                continue;
            }
            if (c + (size_t)len > end)
                break;
            cols[i] = column_value(&dc, oids[i], buf.data + c, len);
            if (dc.err)
                break;
            c += (size_t)len;
        }
        if (dc.err || i != ncols) {
            free(oids);
            free(cols);
            free(rows);
            return fail(dc.err ? dc.err : "pg: malformed DataRow");
        }
        if (nrows == cap) {
            aura_v* grown = realloc(rows, sizeof *rows * cap * 2 * stride);
            if (!grown) {
                free(oids);
                free(cols);
                free(rows);
                return fail("pg: out of memory");
            }
            rows = grown;
            cap *= 2;
        }
        if (use_rows) {
            /* rows holds the cells row major; cap counts rows */
            memcpy(rows + nrows * ncols, cols, sizeof *cols * ncols);
            ++nrows;
        } else {
            rows[nrows++] = g_host->make_list(cols, ncols);
        }
        pos = end;
    }
    out[0] = use_rows ? make_rows_now(rows, nrows, ncols) : g_host->make_list(rows, nrows);
    out[1] = g_host->make_int((int64_t)pos);
    free(oids);
    free(cols);
    free(rows);
    return g_host->make_vector(out, 2);
}

/* Text-format DataRows (simple Query): the same a scalar fast path as
 * aura-pg's pg-decode-text, for OIDs whose text representation is the
 * value. Arrays/bytea/vector return to the Aura path via the Aura-side
 * format guard. */
static int is_text_supported(uint32_t oid) {
    if (g_nvec != 0 && is_vector_oid(oid))
        return 0;
    switch (oid) {
    case 17: case 1007: case 1016: case 1021: case 1022:
        return 0;
    default:
        return 1;
    }
}

static int parse_i64_text(const uint8_t* p, int32_t len, int64_t* out) {
    int i = 0, neg = 0;
    uint64_t v = 0;
    if (len <= 0)
        return 0;
    if (p[0] == '-') { neg = 1; i = 1; }
    else if (p[0] == '+') i = 1;
    if (i >= len)
        return 0;
    for (; i < len; ++i) {
        if (p[i] < '0' || p[i] > '9')
            return 0;
        v = v * 10u + (uint64_t)(p[i] - '0');
        if (v > 9223372036854775807ULL + (uint64_t)neg)
            return 0;
    }
    *out = neg ? -(int64_t)v : (int64_t)v;
    return 1;
}

static aura_v text_column_value(decoder* dc, uint32_t oid, const uint8_t* p, int32_t len) {
    int64_t iv;
    char buf[80];
    char* end = 0;
    double dv;
    switch (oid) {
    case 16:
        if (len != 1) break;
        return (p[0] == 't') ? (aura_v)AURA_V_TRUE : (aura_v)AURA_V_FALSE;
    case 20: case 21: case 23: case 26:
        if (!parse_i64_text(p, len, &iv)) {
            dc->err = "pg: bad numeric text";
            return 0;
        }
        return g_host->make_int(iv);
    case 700: case 701:
        if (len <= 0 || (size_t)len >= sizeof buf) {
            dc->err = "pg: bad float text";
            return 0;
        }
        memcpy(buf, p, (size_t)len);
        buf[len] = 0;
        if (strcmp(buf, "NaN") == 0 || strcmp(buf, "nan") == 0)
            return g_host->make_float((double)(0.0 / 0.0));
        if (strcmp(buf, "Infinity") == 0 || strcmp(buf, "inf") == 0)
            return g_host->make_float((double)(1.0 / 0.0));
        if (strcmp(buf, "-Infinity") == 0 || strcmp(buf, "-inf") == 0)
            return g_host->make_float((double)(-1.0 / 0.0));
        dv = strtod(buf, &end);
        if (!end || *end != 0) {
            dc->err = "pg: bad float text";
            return 0;
        }
        return g_host->make_float(dv);
    default:
        return string_value(p, (size_t)len);
    }
    dc->err = "pg: bad text column length";
    return 0;
}

static aura_v pg_decode_text_rows(const aura_v* args, size_t nargs) {
    aura_bytes_view buf, oidv;
    int64_t off = 0;
    size_t ncols, pos, cap = 256, nrows = 0;
    uint32_t* oids;
    aura_v* cols;
    aura_v* rows;
    aura_v out[2];
    decoder dc;
    size_t i;
    int use_rows;
    size_t stride;
    if (nargs != 4 || g_host->bytes_view(args[0], &buf) != 0 || g_host->as_int(args[1], &off) != 0 ||
        g_host->bytes_view(args[2], &oidv) != 0 || off < 0 || (size_t)off > buf.len || oidv.len % 4 != 0)
        return fail("pg: decode_text_rows expects buf off oids null");
    ncols = oidv.len / 4;
    if (ncols > MAX_COLS)
        return fail("pg: too many columns");
    oids = malloc(sizeof *oids * (ncols + 1));
    cols = malloc(sizeof *cols * (ncols + 1));
    use_rows = has_make_rows() && ncols > 0;
    stride = use_rows ? ncols : 1;
    rows = malloc(sizeof *rows * cap * stride);
    if (!oids || !cols || !rows) {
        free(oids);
        free(cols);
        free(rows);
        return fail("pg: out of memory");
    }
    for (i = 0; i < ncols; ++i) {
        oids[i] = rd_u32(oidv.data + 4 * i);
        if (!is_text_supported(oids[i])) {
            free(oids);
            free(cols);
            free(rows);
            return fail("pg: text decode unsupported for type oid");
        }
    }
    dc.null = args[3];
    dc.err = 0;
    pos = (size_t)off;
    while (pos + 5 <= buf.len && buf.data[pos] == 'D') {
        uint32_t mlen = rd_u32(buf.data + pos + 1);
        const uint8_t* body = buf.data + pos + 5;
        size_t end, c;
        int16_t n;
        if (mlen < 6 || pos + 1 + (size_t)mlen > buf.len)
            break;
        end = pos + 1 + (size_t)mlen;
        n = rd_s16(body);
        if (n < 0 || (size_t)n != ncols) {
            free(oids);
            free(cols);
            free(rows);
            return fail("pg: DataRow column count does not match the RowDescription");
        }
        c = pos + 7;
        for (i = 0; i < ncols; ++i) {
            int32_t len;
            if (c + 4 > end)
                break;
            len = rd_s32(buf.data + c);
            c += 4;
            if (len < 0) {
                cols[i] = dc.null;
                continue;
            }
            if (c + (size_t)len > end)
                break;
            cols[i] = text_column_value(&dc, oids[i], buf.data + c, len);
            if (dc.err)
                break;
            c += (size_t)len;
        }
        if (dc.err || i != ncols) {
            free(oids);
            free(cols);
            free(rows);
            return fail(dc.err ? dc.err : "pg: malformed DataRow");
        }
        if (nrows == cap) {
            aura_v* grown = realloc(rows, sizeof *rows * cap * 2 * stride);
            if (!grown) {
                free(oids);
                free(cols);
                free(rows);
                return fail("pg: out of memory");
            }
            rows = grown;
            cap *= 2;
        }
        if (use_rows) {
            memcpy(rows + nrows * ncols, cols, sizeof *cols * ncols);
            ++nrows;
        } else {
            rows[nrows++] = g_host->make_list(cols, ncols);
        }
        pos = end;
    }
    out[0] = use_rows ? make_rows_now(rows, nrows, ncols) : g_host->make_list(rows, nrows);
    out[1] = g_host->make_int((int64_t)pos);
    free(oids);
    free(cols);
    free(rows);
    return g_host->make_vector(out, 2);
}

static aura_v pg_set_vector_oid(const aura_v* args, size_t nargs) {
    int64_t oid = 0;
    int i;
    if (nargs != 1 || g_host->as_int(args[0], &oid) != 0 || oid <= 0 || oid > 0xffffffffLL)
        return fail("pg: set_vector_oid expects a type oid");
    for (i = 0; i < g_nvec; ++i)
        if (g_vector_oids[i] == (uint32_t)oid)
            return g_host->make_int(oid);
    if (g_nvec >= MAX_VECTOR_OIDS)
        return fail("pg: too many vector oids");
    g_vector_oids[g_nvec++] = (uint32_t)oid;
    return g_host->make_int(oid);
}

static aura_v pg_supported(const aura_v* args, size_t nargs) {
    int64_t oid = 0;
    if (nargs != 1 || g_host->as_int(args[0], &oid) != 0 || oid < 0 || oid > 0xffffffffLL)
        return g_host->make_int(0);
    return g_host->make_int(is_supported((uint32_t)oid));
}

static void publish(void (*reg)(const aura_prim_desc*), const char* name, const char* sig, uint32_t flags,
                    aura_v (*fn)(const aura_v*, size_t)) {
    aura_prim_desc d;
    memset(&d, 0, sizeof d);
    d.name = name;
    d.sig = sig;
    d.effects = 0;
    d.flags = flags;
    d.fn = fn;
    reg(&d);
}

/* ── Full-path native protocol engine (aura-pg#28 / aura#6059) ─────────
 *
 * Adds per-connection C receive/send buffer handles, single-pass reply
 * collection (RowDescription + text/binary DataRows via make_rows_typed +
 * CommandComplete + ErrorResponse + NotificationResponse + ReadyForQuery),
 * query framing, and fiber-aware non-blocking TCP round-trips via wait_fd.
 */

typedef struct pg_conn_buf {
    uint8_t* data;
    size_t head;
    size_t tail;
    size_t cap;
    uint8_t* sbuf;
    size_t scap;
    uint8_t* pbuf;
    size_t plen;
    size_t pcap;
    uint16_t nparams;
} pg_conn_buf;

static void pg_buf_free(void* ptr) {
    pg_conn_buf* b = (pg_conn_buf*)ptr;
    if (!b)
        return;
    free(b->data);
    free(b->sbuf);
    free(b->pbuf);
    free(b);
}

static int pg_buf_reserve(pg_conn_buf* b, size_t extra) {
    size_t used = b->tail - b->head;
    if (used == 0) {
        b->head = 0;
        b->tail = 0;
    }
    if (b->cap - b->tail >= extra)
        return 0;
    if (b->head > 0 && b->cap - used >= extra) {
        memmove(b->data, b->data + b->head, used);
        b->head = 0;
        b->tail = used;
        return 0;
    }
    {
        size_t need = used + extra;
        size_t cap = b->cap ? b->cap : 8192;
        uint8_t* grown;
        while (cap < need)
            cap *= 2;
        if (b->head > 0 && used > 0) {
            memmove(b->data, b->data + b->head, used);
            b->head = 0;
            b->tail = used;
        }
        grown = realloc(b->data, cap);
        if (!grown)
            return -1;
        b->data = grown;
        b->cap = cap;
        return 0;
    }
}

static int pg_sbuf_reserve(pg_conn_buf* b, size_t need) {
    size_t cap;
    uint8_t* grown;
    if (b->scap >= need)
        return 0;
    cap = b->scap ? b->scap : 4096;
    while (cap < need)
        cap *= 2;
    grown = realloc(b->sbuf, cap);
    if (!grown)
        return -1;
    b->sbuf = grown;
    b->scap = cap;
    return 0;
}

static aura_v pg_buf_new(const aura_v* args, size_t nargs) {
    pg_conn_buf* b;
    (void)args;
    if (nargs != 0)
        return fail("pg: buf_new takes no arguments");
    b = calloc(1, sizeof *b);
    if (!b)
        return fail("pg: out of memory");
    b->cap = 8192;
    b->data = malloc(b->cap);
    b->scap = 4096;
    b->sbuf = malloc(b->scap);
    if (!b->data || !b->sbuf) {
        pg_buf_free(b);
        return fail("pg: out of memory");
    }
    return g_host->make_handle(b, pg_buf_free);
}

static pg_conn_buf* unwrap_buf(aura_v v) {
    void* p = 0;
    if (g_host->handle_ptr(v, &p) != 0 || !p)
        return 0;
    return (pg_conn_buf*)p;
}

static aura_v pg_buf_push(const aura_v* args, size_t nargs) {
    pg_conn_buf* b;
    aura_bytes_view v;
    if (nargs != 2 || !(b = unwrap_buf(args[0])) || g_host->bytes_view(args[1], &v) != 0)
        return fail("pg: buf_push expects handle and bytes");
    if (v.len > 0) {
        if (pg_buf_reserve(b, v.len) != 0) {
            if (v.release) v.release(v.cookie);
            return fail("pg: out of memory");
        }
        memcpy(b->data + b->tail, v.data, v.len);
        b->tail += v.len;
    }
    if (v.release) v.release(v.cookie);
    return g_host->make_int((int64_t)(b->tail - b->head));
}

static aura_v pg_buf_drain(const aura_v* args, size_t nargs) {
    pg_conn_buf* b;
    aura_v res;
    if (nargs != 1 || !(b = unwrap_buf(args[0])))
        return fail("pg: buf_drain expects handle");
    res = g_host->make_bytes(b->data + b->head, b->tail - b->head);
    b->head = 0;
    b->tail = 0;
    return res;
}

static aura_v pg_buf_len(const aura_v* args, size_t nargs) {
    pg_conn_buf* b;
    if (nargs != 1 || !(b = unwrap_buf(args[0])))
        return fail("pg: buf_len expects handle");
    return g_host->make_int((int64_t)(b->tail - b->head));
}

static void wr_u32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xffu);
    p[1] = (uint8_t)((v >> 16) & 0xffu);
    p[2] = (uint8_t)((v >> 8) & 0xffu);
    p[3] = (uint8_t)(v & 0xffu);
}

static aura_v pg_encode_query(const aura_v* args, size_t nargs) {
    aura_bytes_view sv;
    uint8_t stack_buf[1024];
    uint8_t* out;
    size_t total;
    aura_v res;
    if (nargs != 1 || g_host->bytes_view(args[0], &sv) != 0)
        return fail("pg: encode_query expects string or bytes");
    if (sv.len > 0x7ffffff0u) {
        if (sv.release) sv.release(sv.cookie);
        return fail("pg: query too large");
    }
    total = 6 + sv.len;
    out = total <= sizeof stack_buf ? stack_buf : malloc(total);
    if (!out) {
        if (sv.release) sv.release(sv.cookie);
        return fail("pg: out of memory");
    }
    out[0] = 'Q';
    wr_u32(out + 1, (uint32_t)(5 + sv.len));
    if (sv.len > 0)
        memcpy(out + 5, sv.data, sv.len);
    out[5 + sv.len] = 0;
    if (sv.release) sv.release(sv.cookie);
    res = g_host->make_bytes(out, total);
    if (out != stack_buf)
        free(out);
    return res;
}

/* ── Full-type text cell decoder (matches decode.aura bit-for-bit) ─── */

static int parse_f64_text(const uint8_t* p, size_t len, double* out) {
    char buf[96];
    char* end = 0;
    if (len == 0 || len >= sizeof buf)
        return 0;
    memcpy(buf, p, len);
    buf[len] = 0;
    if (strcmp(buf, "NaN") == 0 || strcmp(buf, "nan") == 0) {
        *out = (double)(0.0 / 0.0);
        return 1;
    }
    if (strcmp(buf, "Infinity") == 0 || strcmp(buf, "inf") == 0) {
        *out = (double)(1.0 / 0.0);
        return 1;
    }
    if (strcmp(buf, "-Infinity") == 0 || strcmp(buf, "-inf") == 0) {
        *out = (double)(-1.0 / 0.0);
        return 1;
    }
    *out = strtod(buf, &end);
    return end != 0 && *end == 0;
}

static int hex_nibble(uint8_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

#ifdef AURA_EXT_HAS_MAKE_ROWS_TYPED
static int decode_text_bytea_cell(decoder* dc, typed_batch* tb, aura_cell* cell, const uint8_t* p, int32_t len) {
    size_t hex_len, nbytes, i;
    char* dst;
    if (len < 2 || p[0] != '\\' || p[1] != 'x') {
        dc->err = "pg: bytea must use bytea_output = hex";
        return -1;
    }
    hex_len = (size_t)len - 2;
    if ((hex_len & 1u) != 0) {
        dc->err = "pg: bad hex bytea";
        return -1;
    }
    nbytes = hex_len / 2;
    dst = arena_reserve(tb, nbytes);
    if (!dst) {
        dc->err = "pg: out of memory";
        return -1;
    }
    for (i = 0; i < nbytes; ++i) {
        int hi = hex_nibble(p[2 + 2 * i]);
        int lo = hex_nibble(p[2 + 2 * i + 1]);
        if (hi < 0 || lo < 0) {
            dc->err = "pg: bad hex bytea";
            return -1;
        }
        dst[i] = (char)((hi << 4) | lo);
    }
    cell->kind = CELL_ARENA | AURA_CELL_BYTES;
    cell->len = (uint32_t)nbytes;
    cell->u.i = (int64_t)tb->text_len;
    tb->text_len += nbytes;
    return 0;
}

static int decode_text_vector_cell(decoder* dc, typed_batch* tb, aura_cell* cell, const uint8_t* p, int32_t len) {
    size_t s = 0, e = (size_t)len;
    size_t start_idx = tb->nums_len;
    size_t count = 0;
    if (len < 2 || p[0] != '[' || p[len - 1] != ']') {
        dc->err = "pg: bad vector text";
        return -1;
    }
    s = 1;
    e = (size_t)len - 1;
    while (s < e && (p[s] == ' ' || p[s] == '\t' || p[s] == '\r' || p[s] == '\n')) ++s;
    while (e > s && (p[e - 1] == ' ' || p[e - 1] == '\t' || p[e - 1] == '\r' || p[e - 1] == '\n')) --e;
    if (s == e) {
        dc->err = "pg: vector must have at least 1 dimension";
        return -1;
    }
    while (s <= e) {
        size_t comma = s;
        size_t ps, pe;
        double dv;
        while (comma < e && p[comma] != ',') ++comma;
        ps = s;
        pe = comma;
        while (ps < pe && (p[ps] == ' ' || p[ps] == '\t' || p[ps] == '\r' || p[ps] == '\n')) ++ps;
        while (pe > ps && (p[pe - 1] == ' ' || p[pe - 1] == '\t' || p[pe - 1] == '\r' || p[pe - 1] == '\n')) --pe;
        if (ps == pe || !parse_f64_text(p + ps, pe - ps, &dv)) {
            tb->nums_len = start_idx;
            dc->err = "pg: bad vector text";
            return -1;
        }
        if (count >= 16000) {
            tb->nums_len = start_idx;
            dc->err = "pg: vector dimension exceeds 16000";
            return -1;
        }
        if (tb->nums_len >= tb->nums_cap) {
            size_t cap = tb->nums_cap ? tb->nums_cap * 2 : 1024;
            double* grown = realloc(tb->nums, cap * sizeof *grown);
            if (!grown) {
                tb->nums_len = start_idx;
                dc->err = "pg: out of memory";
                return -1;
            }
            tb->nums = grown;
            tb->nums_cap = cap;
        }
        tb->nums[tb->nums_len++] = dv;
        ++count;
        if (comma == e) break;
        s = comma + 1;
        if (s == e) {
            /* trailing comma */
            tb->nums_len = start_idx;
            dc->err = "pg: bad vector text";
            return -1;
        }
    }
    cell->kind = CELL_ARENA | AURA_CELL_FLOATS;
    cell->len = (uint32_t)count;
    cell->u.i = (int64_t)start_idx;
    return 0;
}

static int decode_text_array_cell(decoder* dc, typed_batch* tb, aura_cell* cell, uint32_t oid, const uint8_t* p,
                                  int32_t len) {
    int is_float = (oid == 1021 || oid == 1022);
    size_t s, e, count = 0, cap = 16;
    aura_v* items = 0;
    size_t start_idx = tb->nums_len;
    int all_floats = is_float;
    if (len < 2 || p[0] != '{' || p[len - 1] != '}') {
        dc->err = "pg: bad array text";
        return -1;
    }
    if (len == 2) {
        cell_value(cell, g_host->make_vector(0, 0));
        return 0;
    }
    s = 1;
    e = (size_t)len - 1;
    /* Quick scan: if float array has no NULL, go straight to float arena */
    if (all_floats) {
        size_t pos = s;
        while (pos < e) {
            size_t comma = pos;
            while (comma < e && p[comma] != ',') ++comma;
            if (comma - pos == 4 && memcmp(p + pos, "NULL", 4) == 0) {
                all_floats = 0;
                break;
            }
            if (comma == e) break;
            pos = comma + 1;
        }
    }
    if (all_floats) {
        size_t pos = s;
        while (pos <= e) {
            size_t comma = pos;
            double dv;
            while (comma < e && p[comma] != ',') ++comma;
            if (!parse_f64_text(p + pos, comma - pos, &dv)) {
                tb->nums_len = start_idx;
                dc->err = "pg: bad numeric text";
                return -1;
            }
            if (tb->nums_len >= tb->nums_cap) {
                size_t ncap = tb->nums_cap ? tb->nums_cap * 2 : 1024;
                double* grown = realloc(tb->nums, ncap * sizeof *grown);
                if (!grown) {
                    tb->nums_len = start_idx;
                    dc->err = "pg: out of memory";
                    return -1;
                }
                tb->nums = grown;
                tb->nums_cap = ncap;
            }
            tb->nums[tb->nums_len++] = dv;
            ++count;
            if (comma == e) break;
            pos = comma + 1;
        }
        cell->kind = CELL_ARENA | AURA_CELL_FLOATS;
        cell->len = (uint32_t)count;
        cell->u.i = (int64_t)start_idx;
        return 0;
    }
    items = malloc(cap * sizeof *items);
    if (!items) {
        dc->err = "pg: out of memory";
        return -1;
    }
    {
        size_t pos = s;
        while (pos <= e) {
            size_t comma = pos;
            aura_v v;
            while (comma < e && p[comma] != ',') ++comma;
            if (comma - pos == 4 && memcmp(p + pos, "NULL", 4) == 0) {
                v = dc->null;
            } else if (is_float) {
                double dv;
                if (!parse_f64_text(p + pos, comma - pos, &dv)) {
                    free(items);
                    dc->err = "pg: bad numeric text";
                    return -1;
                }
                v = g_host->make_float(dv);
            } else {
                int64_t iv;
                if (!parse_i64_text(p + pos, (int32_t)(comma - pos), &iv)) {
                    free(items);
                    dc->err = "pg: bad numeric text";
                    return -1;
                }
                v = int8_value(iv);
            }
            if (count == cap) {
                aura_v* grown = realloc(items, cap * 2 * sizeof *items);
                if (!grown) {
                    free(items);
                    dc->err = "pg: out of memory";
                    return -1;
                }
                items = grown;
                cap *= 2;
            }
            items[count++] = v;
            if (comma == e) break;
            pos = comma + 1;
        }
    }
    cell_value(cell, g_host->make_vector(items, count));
    free(items);
    return 0;
}

static int text_column_cell(decoder* dc, typed_batch* tb, aura_cell* cell, uint32_t oid, const uint8_t* p,
                            int32_t len) {
    int64_t iv;
    double dv;
    switch (oid) {
    case 16:
        cell_value(cell, (len == 1 && p[0] == 't') ? (aura_v)AURA_V_TRUE : (aura_v)AURA_V_FALSE);
        return 0;
    case 20: case 21: case 23: case 26:
        if (!parse_i64_text(p, len, &iv)) {
            dc->err = "pg: bad numeric text";
            return -1;
        }
        cell_int(cell, iv);
        return 0;
    case 700: case 701:
        if (!parse_f64_text(p, (size_t)len, &dv)) {
            dc->err = "pg: bad float text";
            return -1;
        }
        cell_float(cell, dv);
        return 0;
    case 17:
        return decode_text_bytea_cell(dc, tb, cell, p, len);
    case 1007: case 1016: case 1021: case 1022:
        return decode_text_array_cell(dc, tb, cell, oid, p, len);
    default:
        if (g_nvec != 0 && is_vector_oid(oid))
            return decode_text_vector_cell(dc, tb, cell, p, len);
        cell_data(cell, AURA_CELL_STRING, p, (size_t)len);
        return 0;
    }
}

/* ── Single-pass reply collector (until ReadyForQuery 'Z') ─────────── */

typedef struct pg_col_meta {
    const uint8_t* name;
    size_t name_len;
    uint32_t table_oid;
    int16_t col_num;
    uint32_t type_oid;
    int16_t type_size;
    int32_t type_mod;
    int16_t format;
} pg_col_meta;

static int has_ready_for_query(const uint8_t* data, size_t head, size_t tail) {
    size_t pos = head;
    while (pos + 5 <= tail) {
        uint8_t tag = data[pos];
        uint32_t mlen = rd_u32(data + pos + 1);
        if (mlen < 4)
            return -1;
        if (pos + 1 + (size_t)mlen > tail)
            return 0;
        pos += 1 + (size_t)mlen;
        if (tag == 'Z')
            return 1;
    }
    return 0;
}

static void resolve_arena_cells(typed_batch* tb, size_t ncells) {
    size_t i;
    for (i = 0; i < ncells; ++i) {
        aura_cell* cell = &tb->cells[i];
        if (!(cell->kind & CELL_ARENA))
            continue;
        cell->kind &= ~CELL_ARENA;
        if (cell->kind == AURA_CELL_STRING || cell->kind == AURA_CELL_BYTES)
            cell->u.p = tb->text + cell->u.i;
        else
            cell->u.p = tb->nums + cell->u.i;
    }
}

static aura_v build_result_vec(const pg_col_meta* cols, size_t ncols, typed_batch* tb, size_t nrows,
                               const uint8_t* tag_ptr, size_t tag_len) {
    aura_v res[4];
    aura_v col_names_stack[32];
    aura_v raw_fields_stack[32];
    aura_v* col_names = ncols <= 32 ? col_names_stack : malloc(ncols * sizeof *col_names);
    aura_v* raw_fields = ncols <= 32 ? raw_fields_stack : malloc(ncols * sizeof *raw_fields);
    size_t i;
    if (!col_names || !raw_fields) {
        if (col_names && col_names != col_names_stack) free(col_names);
        if (raw_fields && raw_fields != raw_fields_stack) free(raw_fields);
        return fail("pg: out of memory");
    }
    for (i = 0; i < ncols; ++i) {
        aura_v nm = g_host->make_string((const char*)cols[i].name, cols[i].name_len);
        aura_v fvec[7];
        col_names[i] = nm;
        fvec[0] = nm;
        fvec[1] = g_host->make_int((int64_t)cols[i].table_oid);
        fvec[2] = g_host->make_int((int64_t)cols[i].col_num);
        fvec[3] = g_host->make_int((int64_t)cols[i].type_oid);
        fvec[4] = g_host->make_int((int64_t)cols[i].type_size);
        fvec[5] = g_host->make_int((int64_t)cols[i].type_mod);
        fvec[6] = g_host->make_int((int64_t)cols[i].format);
        raw_fields[i] = g_host->make_vector(fvec, 7);
    }
    res[0] = ncols ? g_host->make_list(raw_fields, ncols) : g_host->make_list(0, 0);
    res[1] = ncols ? g_host->make_list(col_names, ncols) : g_host->make_list(0, 0);
    if (nrows > 0 && ncols > 0) {
        resolve_arena_cells(tb, nrows * ncols);
        res[2] = g_host->make_rows_typed(tb->cells, nrows, ncols);
    } else if (nrows > 0) {
        /* 0-column rows (rare): list of nrows empty lists */
        aura_v* empties = malloc(nrows * sizeof *empties);
        if (!empties) {
            if (col_names != col_names_stack) free(col_names);
            if (raw_fields != raw_fields_stack) free(raw_fields);
            return fail("pg: out of memory");
        }
        for (i = 0; i < nrows; ++i) empties[i] = g_host->make_list(0, 0);
        res[2] = g_host->make_list(empties, nrows);
        free(empties);
    } else {
        res[2] = g_host->make_list(0, 0);
    }
    res[3] = g_host->make_string((const char*)tag_ptr, tag_len);
    if (col_names != col_names_stack) free(col_names);
    if (raw_fields != raw_fields_stack) free(raw_fields);
    return g_host->make_vector(res, 4);
}

static aura_v parse_error_fields(const uint8_t* body, size_t blen) {
    aura_v items_stack[16];
    aura_v* items = items_stack;
    size_t n = 0, cap = 16, off = 0;
    while (off < blen && body[off] != 0) {
        uint8_t code = body[off++];
        const uint8_t* z = memchr(body + off, 0, blen - off);
        size_t slen = z ? (size_t)(z - (body + off)) : (blen - off);
        aura_v pair[2];
        pair[0] = g_host->make_int((int64_t)code);
        pair[1] = g_host->make_string((const char*)(body + off), slen);
        if (n == cap) {
            size_t ncap = cap * 2;
            aura_v* grown = (items == items_stack) ? malloc(ncap * sizeof *grown) : realloc(items, ncap * sizeof *grown);
            if (!grown) {
                if (items != items_stack) free(items);
                return fail("pg: out of memory");
            }
            if (items == items_stack)
                memcpy(grown, items_stack, n * sizeof *grown);
            items = grown;
            cap = ncap;
        }
        items[n++] = g_host->make_vector(pair, 2);
        off += slen + (z ? 1 : 0);
    }
    {
        aura_v out = g_host->make_list(items, n);
        if (items != items_stack) free(items);
        return out;
    }
}

/* Parse all messages from b->head through ReadyForQuery ('Z').
 * Caller must have verified has_ready_for_query() == 1. */
static aura_v collect_reply_from_buf(pg_conn_buf* b, aura_v null_sym) {
    size_t pos = b->head;
    pg_col_meta cols_stack[32];
    pg_col_meta* cols = cols_stack;
    size_t cols_cap = 32, ncols = 0;

    typed_batch tb;
    size_t cells_cap = 0, nrows = 0;

    aura_v results_stack[16];
    aura_v* results = results_stack;
    size_t nresults = 0, res_cap = 16;

    aura_v params_stack[8];
    aura_v* params = params_stack;
    size_t nparams = 0, param_cap = 8;

    aura_v notes_stack[8];
    aura_v* notes = notes_stack;
    size_t nnotes = 0, note_cap = 8;

    int64_t pid = -1;
    char tx_status = 'I';
    const char* decode_err = 0;
    aura_v server_err = (aura_v)AURA_V_FALSE;
    int has_server_err = 0;
    decoder dc;
    aura_v out[6];

    memset(&tb, 0, sizeof tb);
    dc.null = null_sym;
    dc.err = 0;

    while (pos + 5 <= b->tail) {
        uint8_t tag = b->data[pos];
        uint32_t mlen = rd_u32(b->data + pos + 1);
        const uint8_t* body = b->data + pos + 5;
        size_t blen = (size_t)mlen - 4;
        pos += 1 + (size_t)mlen;

        if (tag == 'Z') {
            if (blen >= 1)
                tx_status = (char)body[0];
            break;
        } else if (tag == '1' || tag == '2' || tag == '3' || tag == 'n' || tag == 'N' || tag == 't') {
            continue;
        } else if (tag == 'T') {
            int16_t n;
            size_t off = 2, i;
            if (blen < 2) {
                decode_err = "pg: malformed RowDescription";
                continue;
            }
            n = rd_s16(body);
            if (n < 0 || n > MAX_COLS) {
                decode_err = "pg: invalid column count";
                continue;
            }
            if ((size_t)n > cols_cap) {
                pg_col_meta* grown = (cols == cols_stack) ? malloc((size_t)n * sizeof *grown)
                                                          : realloc(cols, (size_t)n * sizeof *grown);
                if (!grown) {
                    decode_err = "pg: out of memory";
                    continue;
                }
                cols = grown;
                cols_cap = (size_t)n;
            }
            ncols = (size_t)n;
            nrows = 0;
            tb.text_len = 0;
            tb.nums_len = 0;
            for (i = 0; i < ncols; ++i) {
                const uint8_t* z = memchr(body + off, 0, blen - off);
                if (!z || (size_t)(z - body) + 19 > blen) {
                    decode_err = "pg: malformed RowDescription";
                    ncols = 0;
                    break;
                }
                cols[i].name = body + off;
                cols[i].name_len = (size_t)(z - (body + off));
                off = (size_t)(z - body) + 1;
                cols[i].table_oid = rd_u32(body + off);
                cols[i].col_num = rd_s16(body + off + 4);
                cols[i].type_oid = rd_u32(body + off + 6);
                cols[i].type_size = rd_s16(body + off + 10);
                cols[i].type_mod = rd_s32(body + off + 12);
                cols[i].format = rd_s16(body + off + 16);
                off += 18;
            }
        } else if (tag == 'D') {
            int16_t n;
            size_t c = 2, i;
            aura_cell* row;
            if (decode_err || has_server_err)
                continue;
            if (blen < 2) {
                decode_err = "pg: malformed DataRow";
                continue;
            }
            n = rd_s16(body);
            if (n < 0 || (size_t)n != ncols) {
                decode_err = "pg: DataRow column count does not match the RowDescription";
                continue;
            }
            if (ncols > 0) {
                size_t need = (nrows + 1) * ncols;
                if (need > cells_cap) {
                    size_t ncap = cells_cap ? cells_cap * 2 : 16 * ncols;
                    while (ncap < need)
                        ncap *= 2;
                    aura_cell* grown = realloc(tb.cells, ncap * sizeof *grown);
                    if (!grown) {
                        decode_err = "pg: out of memory";
                        continue;
                    }
                    tb.cells = grown;
                    cells_cap = ncap;
                }
                row = tb.cells + nrows * ncols;
                dc.err = 0;
                for (i = 0; i < ncols; ++i) {
                    int32_t clen;
                    if (c + 4 > blen) {
                        dc.err = "pg: malformed DataRow";
                        break;
                    }
                    clen = rd_s32(body + c);
                    c += 4;
                    if (clen < 0) {
                        cell_value(&row[i], null_sym);
                        continue;
                    }
                    if (c + (size_t)clen > blen) {
                        dc.err = "pg: malformed DataRow";
                        break;
                    }
                    if (cols[i].format == 1) {
                        if (column_cell(&dc, &tb, &row[i], cols[i].type_oid, body + c, clen) != 0)
                            break;
                    } else {
                        if (text_column_cell(&dc, &tb, &row[i], cols[i].type_oid, body + c, clen) != 0)
                            break;
                    }
                    c += (size_t)clen;
                }
                if (dc.err) {
                    decode_err = dc.err;
                    continue;
                }
            }
            ++nrows;
        } else if (tag == 'C' || tag == 'I') {
            const uint8_t* tptr = (tag == 'C' && blen > 0) ? body : (const uint8_t*)"";
            size_t tlen = 0;
            aura_v rvec;
            if (tag == 'C' && blen > 0) {
                const uint8_t* z = memchr(body, 0, blen);
                tlen = z ? (size_t)(z - body) : blen;
            }
            if (!decode_err && !has_server_err) {
                rvec = build_result_vec(cols, ncols, &tb, nrows, tptr, tlen);
                if (nresults == res_cap) {
                    size_t ncap = res_cap * 2;
                    aura_v* grown = (results == results_stack) ? malloc(ncap * sizeof *grown)
                                                               : realloc(results, ncap * sizeof *grown);
                    if (!grown) {
                        decode_err = "pg: out of memory";
                    } else {
                        if (results == results_stack)
                            memcpy(grown, results_stack, nresults * sizeof *grown);
                        results = grown;
                        res_cap = ncap;
                    }
                }
                if (!decode_err)
                    results[nresults++] = rvec;
            }
            ncols = 0;
            nrows = 0;
            tb.text_len = 0;
            tb.nums_len = 0;
        } else if (tag == 'E') {
            if (!decode_err && !has_server_err) {
                server_err = parse_error_fields(body, blen);
                has_server_err = 1;
            }
            ncols = 0;
            nrows = 0;
            tb.text_len = 0;
            tb.nums_len = 0;
        } else if (tag == 'S') {
            const uint8_t* z1 = memchr(body, 0, blen);
            if (z1) {
                size_t l1 = (size_t)(z1 - body);
                size_t off2 = l1 + 1;
                const uint8_t* z2 = off2 < blen ? memchr(body + off2, 0, blen - off2) : 0;
                size_t l2 = z2 ? (size_t)(z2 - (body + off2)) : (blen > off2 ? blen - off2 : 0);
                aura_v pv[2];
                pv[0] = g_host->make_string((const char*)body, l1);
                pv[1] = g_host->make_string((const char*)(body + off2), l2);
                if (nparams == param_cap) {
                    size_t ncap = param_cap * 2;
                    aura_v* grown = (params == params_stack) ? malloc(ncap * sizeof *grown)
                                                             : realloc(params, ncap * sizeof *grown);
                    if (grown) {
                        if (params == params_stack)
                            memcpy(grown, params_stack, nparams * sizeof *grown);
                        params = grown;
                        param_cap = ncap;
                    }
                }
                if (nparams < param_cap)
                    params[nparams++] = g_host->make_vector(pv, 2);
            }
        } else if (tag == 'K') {
            if (blen >= 4)
                pid = (int64_t)rd_s32(body);
        } else if (tag == 'A') {
            if (blen >= 6) {
                int32_t npid = rd_s32(body);
                const uint8_t* z1 = memchr(body + 4, 0, blen - 4);
                if (z1) {
                    size_t l1 = (size_t)(z1 - (body + 4));
                    size_t off2 = 4 + l1 + 1;
                    const uint8_t* z2 = off2 < blen ? memchr(body + off2, 0, blen - off2) : 0;
                    size_t l2 = z2 ? (size_t)(z2 - (body + off2)) : (blen > off2 ? blen - off2 : 0);
                    aura_v nv[3];
                    nv[0] = g_host->make_int((int64_t)npid);
                    nv[1] = g_host->make_string((const char*)(body + 4), l1);
                    nv[2] = g_host->make_string((const char*)(body + off2), l2);
                    if (nnotes == note_cap) {
                        size_t ncap = note_cap * 2;
                        aura_v* grown = (notes == notes_stack) ? malloc(ncap * sizeof *grown)
                                                               : realloc(notes, ncap * sizeof *grown);
                        if (grown) {
                            if (notes == notes_stack)
                                memcpy(grown, notes_stack, nnotes * sizeof *grown);
                            notes = grown;
                            note_cap = ncap;
                        }
                    }
                    if (nnotes < note_cap)
                        notes[nnotes++] = g_host->make_vector(nv, 3);
                }
            }
        }
    }

    b->head = pos;
    if (b->head == b->tail) {
        b->head = 0;
        b->tail = 0;
    }

    out[0] = nresults ? g_host->make_list(results, nresults) : g_host->make_list(0, 0);
    out[1] = g_host->make_string(&tx_status, 1);
    if (decode_err)
        out[2] = g_host->make_string(decode_err, strlen(decode_err));
    else if (has_server_err)
        out[2] = server_err;
    else
        out[2] = (aura_v)AURA_V_FALSE;
    out[3] = g_host->make_int(pid);
    out[4] = nparams ? g_host->make_list(params, nparams) : g_host->make_list(0, 0);
    out[5] = nnotes ? g_host->make_list(notes, nnotes) : g_host->make_list(0, 0);

    free(tb.cells);
    free(tb.text);
    free(tb.nums);
    if (cols != cols_stack) free(cols);
    if (results != results_stack) free(results);
    if (params != params_stack) free(params);
    if (notes != notes_stack) free(notes);

    return g_host->make_vector(out, 6);
}

static aura_v pg_collect_buf(const aura_v* args, size_t nargs) {
    pg_conn_buf* b;
    int r;
    if (nargs != 2 || !(b = unwrap_buf(args[0])))
        return fail("pg: collect_buf expects handle and null");
    r = has_ready_for_query(b->data, b->head, b->tail);
    if (r < 0)
        return fail("pg: bad message length");
    if (r == 0)
        return (aura_v)AURA_V_FALSE;
    return collect_reply_from_buf(b, args[1]);
}

/* ── Fiber-aware non-blocking TCP send/recv + round-trip ───────────── */

static const char* tcp_send_all_nb(int fd, const uint8_t* data, size_t len, int64_t timeout_ms) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, data + off, len - off, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            int wr = g_host->wait_fd(fd, AURA_EXT_FD_WRITE, timeout_ms);
            if (wr == AURA_EXT_OK)
                continue;
            if (wr == AURA_EXT_ETIMEDOUT)
                return "pg: timed out sending to the server";
            return "pg: socket send failed";
        }
        return "pg: socket send failed";
    }
    return 0;
}

static const char* tcp_recv_until_ready(pg_conn_buf* b, int fd, int64_t timeout_ms) {
    for (;;) {
        int r = has_ready_for_query(b->data, b->head, b->tail);
        if (r > 0)
            return 0;
        if (r < 0)
            return "pg: bad message length";
        if (pg_buf_reserve(b, 16384) != 0)
            return "pg: out of memory";
        for (;;) {
            ssize_t n = recv(fd, b->data + b->tail, b->cap - b->tail, MSG_DONTWAIT);
            if (n > 0) {
                b->tail += (size_t)n;
                break;
            }
            if (n == 0)
                return "pg: server closed the connection";
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                int wr = g_host->wait_fd(fd, AURA_EXT_FD_READ, timeout_ms);
                if (wr == AURA_EXT_OK)
                    continue;
                if (wr == AURA_EXT_ETIMEDOUT)
                    return "pg: timed out waiting for the server";
                return "pg: server closed the connection";
            }
            return "pg: server closed the connection";
        }
    }
}

static aura_v pg_tcp_query(const aura_v* args, size_t nargs) {
    pg_conn_buf* b;
    int64_t fd = -1, timeout_ms = 30000;
    aura_bytes_view sv;
    size_t total;
    const char* err;
    if (nargs != 5 || !(b = unwrap_buf(args[0])) || g_host->as_int(args[1], &fd) != 0 ||
        g_host->as_int(args[2], &timeout_ms) != 0 || g_host->bytes_view(args[3], &sv) != 0)
        return fail("pg: tcp_query expects buf fd timeout sql null");
    if (fd < 0 || sv.len > 0x7ffffff0u) {
        if (sv.release) sv.release(sv.cookie);
        return fail("pg: invalid tcp_query arguments");
    }
    total = 6 + sv.len;
    if (pg_sbuf_reserve(b, total) != 0) {
        if (sv.release) sv.release(sv.cookie);
        return fail("pg: out of memory");
    }
    b->sbuf[0] = 'Q';
    wr_u32(b->sbuf + 1, (uint32_t)(5 + sv.len));
    if (sv.len > 0)
        memcpy(b->sbuf + 5, sv.data, sv.len);
    b->sbuf[5 + sv.len] = 0;
    if (sv.release) sv.release(sv.cookie);

    err = tcp_send_all_nb((int)fd, b->sbuf, total, timeout_ms);
    if (err)
        return fail(err);
    err = tcp_recv_until_ready(b, (int)fd, timeout_ms);
    if (err)
        return fail(err);
    return collect_reply_from_buf(b, args[4]);
}

static aura_v pg_tcp_roundtrip(const aura_v* args, size_t nargs) {
    pg_conn_buf* b;
    int64_t fd = -1, timeout_ms = 30000;
    aura_bytes_view fv;
    const char* err;
    if (nargs != 5 || !(b = unwrap_buf(args[0])) || g_host->as_int(args[1], &fd) != 0 ||
        g_host->as_int(args[2], &timeout_ms) != 0 || g_host->bytes_view(args[3], &fv) != 0)
        return fail("pg: tcp_roundtrip expects buf fd timeout frame null");
    if (fd < 0) {
        if (fv.release) fv.release(fv.cookie);
        return fail("pg: invalid fd");
    }
    err = tcp_send_all_nb((int)fd, fv.data, fv.len, timeout_ms);
    if (fv.release) fv.release(fv.cookie);
    if (err)
        return fail(err);
    err = tcp_recv_until_ready(b, (int)fd, timeout_ms);
    if (err)
        return fail(err);
    return collect_reply_from_buf(b, args[4]);
}

static aura_v pg_tcp_probe(const aura_v* args, size_t nargs) {
    pg_conn_buf* b;
    int64_t fd = -1;
    ssize_t n;
    if (nargs != 2 || !(b = unwrap_buf(args[0])) || g_host->as_int(args[1], &fd) != 0 || fd < 0)
        return g_host->make_int(0);
    if (pg_buf_reserve(b, 4096) != 0)
        return g_host->make_int(0);
    n = recv((int)fd, b->data + b->tail, b->cap - b->tail, MSG_DONTWAIT);
    if (n > 0) {
        b->tail += (size_t)n;
        return g_host->make_int(1);
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        return g_host->make_int(1);
    return g_host->make_int(0);
}

/* ── C-side Bind parameter staging & extended query execution ──────── */

static int pg_pbuf_reserve(pg_conn_buf* b, size_t extra) {
    size_t need = b->plen + extra;
    size_t cap;
    uint8_t* grown;
    if (b->pcap >= need)
        return 0;
    cap = b->pcap ? b->pcap : 1024;
    while (cap < need)
        cap *= 2;
    grown = realloc(b->pbuf, cap);
    if (!grown)
        return -1;
    b->pbuf = grown;
    b->pcap = cap;
    return 0;
}

static void wr_u16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)((v >> 8) & 0xffu);
    p[1] = (uint8_t)(v & 0xffu);
}

static aura_v pg_sbuf_reset(const aura_v* args, size_t nargs) {
    pg_conn_buf* b;
    if (nargs != 1 || !(b = unwrap_buf(args[0])))
        return fail("pg: sbuf_reset expects handle");
    b->plen = 0;
    b->nparams = 0;
    return g_host->make_int(0);
}

static aura_v pg_sbuf_param(const aura_v* args, size_t nargs) {
    pg_conn_buf* b;
    aura_v val, null_sym;
    int64_t iv;
    double dv;
    aura_bytes_view bv;
    char tmp[64];
    int len;
    if (nargs != 3 || !(b = unwrap_buf(args[0])))
        return fail("pg: sbuf_param expects handle val null");
    if (b->nparams == 0xffffu)
        return g_host->make_int(0);
    val = args[1];
    null_sym = args[2];
    if (val == null_sym) {
        if (pg_pbuf_reserve(b, 4) != 0)
            return fail("pg: out of memory");
        wr_u32(b->pbuf + b->plen, 0xffffffffu);
        b->plen += 4;
        b->nparams++;
        return g_host->make_int(1);
    }
    if (val == (aura_v)AURA_V_TRUE || val == (aura_v)AURA_V_FALSE) {
        if (pg_pbuf_reserve(b, 5) != 0)
            return fail("pg: out of memory");
        wr_u32(b->pbuf + b->plen, 1);
        b->pbuf[b->plen + 4] = (val == (aura_v)AURA_V_TRUE) ? 't' : 'f';
        b->plen += 5;
        b->nparams++;
        return g_host->make_int(1);
    }
    if (g_host->as_int(val, &iv) == 0) {
        len = snprintf(tmp, sizeof tmp, "%lld", (long long)iv);
        if (len < 0 || pg_pbuf_reserve(b, 4 + (size_t)len) != 0)
            return fail("pg: out of memory");
        wr_u32(b->pbuf + b->plen, (uint32_t)len);
        memcpy(b->pbuf + b->plen + 4, tmp, (size_t)len);
        b->plen += 4 + (size_t)len;
        b->nparams++;
        return g_host->make_int(1);
    }
    if (g_host->as_float(val, &dv) == 0) {
        len = snprintf(tmp, sizeof tmp, "%.17g", dv);
        if (len < 0 || pg_pbuf_reserve(b, 4 + (size_t)len) != 0)
            return fail("pg: out of memory");
        wr_u32(b->pbuf + b->plen, (uint32_t)len);
        memcpy(b->pbuf + b->plen + 4, tmp, (size_t)len);
        b->plen += 4 + (size_t)len;
        b->nparams++;
        return g_host->make_int(1);
    }
    if (g_host->bytes_view(val, &bv) == 0) {
        if (bv.len > 0x7ffffff0u || pg_pbuf_reserve(b, 4 + bv.len) != 0) {
            if (bv.release) bv.release(bv.cookie);
            return fail("pg: out of memory");
        }
        wr_u32(b->pbuf + b->plen, (uint32_t)bv.len);
        if (bv.len > 0)
            memcpy(b->pbuf + b->plen + 4, bv.data, bv.len);
        b->plen += 4 + bv.len;
        b->nparams++;
        if (bv.release) bv.release(bv.cookie);
        return g_host->make_int(1);
    }
    return g_host->make_int(0); /* fallback for vector / special param */
}

/* Constant 22-byte tail: Describe('P',"") + Execute("",0) + Sync */
static const uint8_t k_desc_exec_sync[22] = {
    'D', 0, 0, 0, 6, 'P', 0,
    'E', 0, 0, 0, 9, 0, 0, 0, 0, 0,
    'S', 0, 0, 0, 4
};

static int build_ext_frame_into_sbuf(pg_conn_buf* b, const uint8_t* name, size_t nlen,
                                     const uint8_t* sql, size_t slen, int has_parse, int res_bin,
                                     size_t* out_total) {
    size_t parse_body = has_parse ? (nlen + 1 + slen + 1 + 2) : 0;
    size_t parse_len = has_parse ? (5 + parse_body) : 0;
    size_t res_len = res_bin ? 4 : 2;
    size_t bind_body = 1 + nlen + 1 + 2 + 2 + b->plen + res_len;
    size_t bind_len = 5 + bind_body;
    size_t total = parse_len + bind_len + sizeof k_desc_exec_sync;
    size_t o = 0;
    if (pg_sbuf_reserve(b, total) != 0)
        return -1;
    if (has_parse) {
        b->sbuf[o++] = 'P';
        wr_u32(b->sbuf + o, (uint32_t)(4 + parse_body)); o += 4;
        if (nlen > 0) { memcpy(b->sbuf + o, name, nlen); o += nlen; }
        b->sbuf[o++] = 0;
        if (slen > 0) { memcpy(b->sbuf + o, sql, slen); o += slen; }
        b->sbuf[o++] = 0;
        wr_u16(b->sbuf + o, 0); o += 2;
    }
    b->sbuf[o++] = 'B';
    wr_u32(b->sbuf + o, (uint32_t)(4 + bind_body)); o += 4;
    b->sbuf[o++] = 0; /* portal = "" */
    if (nlen > 0) { memcpy(b->sbuf + o, name, nlen); o += nlen; }
    b->sbuf[o++] = 0;
    wr_u16(b->sbuf + o, 0); o += 2; /* all text param formats */
    wr_u16(b->sbuf + o, b->nparams); o += 2;
    if (b->plen > 0) { memcpy(b->sbuf + o, b->pbuf, b->plen); o += b->plen; }
    if (res_bin) {
        wr_u16(b->sbuf + o, 1); o += 2;
        wr_u16(b->sbuf + o, 1); o += 2;
    } else {
        wr_u16(b->sbuf + o, 0); o += 2;
    }
    memcpy(b->sbuf + o, k_desc_exec_sync, sizeof k_desc_exec_sync);
    o += sizeof k_desc_exec_sync;
    *out_total = o;
    return 0;
}

static aura_v pg_encode_exec_sbuf(const aura_v* args, size_t nargs) {
    pg_conn_buf* b;
    aura_bytes_view nv, sv;
    int has_parse = 0;
    int64_t res_bin = 0;
    size_t total = 0;
    if (nargs != 4 || !(b = unwrap_buf(args[0])) || g_host->bytes_view(args[1], &nv) != 0 ||
        g_host->as_int(args[3], &res_bin) != 0)
        return fail("pg: encode_exec_sbuf expects buf name sql_or_false res_bin");
    memset(&sv, 0, sizeof sv);
    if (args[2] != (aura_v)AURA_V_FALSE) {
        if (g_host->bytes_view(args[2], &sv) != 0) {
            if (nv.release) nv.release(nv.cookie);
            return fail("pg: encode_exec_sbuf bad sql");
        }
        has_parse = 1;
    }
    if (build_ext_frame_into_sbuf(b, nv.data, nv.len, sv.data, sv.len, has_parse, res_bin != 0, &total) != 0) {
        if (nv.release) nv.release(nv.cookie);
        if (sv.release) sv.release(sv.cookie);
        return fail("pg: out of memory");
    }
    if (nv.release) nv.release(nv.cookie);
    if (sv.release) sv.release(sv.cookie);
    return g_host->make_bytes(b->sbuf, total);
}

static aura_v pg_tcp_exec_sbuf(const aura_v* args, size_t nargs) {
    pg_conn_buf* b;
    int64_t fd = -1, timeout_ms = 30000, res_bin = 0;
    aura_bytes_view nv, sv;
    int has_parse = 0;
    size_t total = 0;
    const char* err;
    if (nargs != 7 || !(b = unwrap_buf(args[0])) || g_host->as_int(args[1], &fd) != 0 ||
        g_host->as_int(args[2], &timeout_ms) != 0 || g_host->bytes_view(args[3], &nv) != 0 ||
        g_host->as_int(args[5], &res_bin) != 0)
        return fail("pg: tcp_exec_sbuf expects buf fd timeout name sql_or_false res_bin null");
    memset(&sv, 0, sizeof sv);
    if (args[4] != (aura_v)AURA_V_FALSE) {
        if (g_host->bytes_view(args[4], &sv) != 0) {
            if (nv.release) nv.release(nv.cookie);
            return fail("pg: tcp_exec_sbuf bad sql");
        }
        has_parse = 1;
    }
    if (fd < 0 || build_ext_frame_into_sbuf(b, nv.data, nv.len, sv.data, sv.len, has_parse, res_bin != 0, &total) != 0) {
        if (nv.release) nv.release(nv.cookie);
        if (sv.release) sv.release(sv.cookie);
        return fail("pg: tcp_exec_sbuf failed");
    }
    if (nv.release) nv.release(nv.cookie);
    if (sv.release) sv.release(sv.cookie);
    err = tcp_send_all_nb((int)fd, b->sbuf, total, timeout_ms);
    if (err)
        return fail(err);
    err = tcp_recv_until_ready(b, (int)fd, timeout_ms);
    if (err)
        return fail(err);
    return collect_reply_from_buf(b, args[6]);
}

#endif /* AURA_EXT_HAS_MAKE_ROWS_TYPED */

int aura_ext_init(const aura_host_api* host, void (*reg)(const aura_prim_desc*)) {
    g_host = host;
    if (host->size < offsetof(aura_host_api, make_list) + sizeof(void*) || host->make_list == 0 ||
        host->make_vector == 0)
        return -1; /* needs aura#5841; aura-pg falls back to the Aura decoder */
    publish(reg, "decode_rows", "(Bytes Int Bytes Any) -> Vector", 0, pg_decode_rows);
    publish(reg, "decode_text_rows", "(Bytes Int Bytes Any) -> Vector", 0, pg_decode_text_rows);
    publish(reg, "supported", "(Int) -> Int", AURA_EXT_PURE, pg_supported);
    publish(reg, "set_vector_oid", "(Int) -> Int", 0, pg_set_vector_oid);
#ifdef AURA_EXT_HAS_MAKE_ROWS_TYPED
    if (has_make_rows_typed() && host->make_handle && host->handle_ptr && host->make_bytes && host->wait_fd) {
        publish(reg, "buf_new", "() -> Handle", 0, pg_buf_new);
        publish(reg, "buf_push", "(Handle Bytes) -> Int", 0, pg_buf_push);
        publish(reg, "buf_drain", "(Handle) -> Bytes", 0, pg_buf_drain);
        publish(reg, "buf_len", "(Handle) -> Int", 0, pg_buf_len);
        publish(reg, "encode_query", "(Any) -> Bytes", 0, pg_encode_query);
        publish(reg, "collect_buf", "(Handle Any) -> Any", 0, pg_collect_buf);
        publish(reg, "tcp_query", "(Handle Int Int Any Any) -> Any", AURA_EXT_FIBER_AWARE, pg_tcp_query);
        publish(reg, "tcp_roundtrip", "(Handle Int Int Bytes Any) -> Any", AURA_EXT_FIBER_AWARE, pg_tcp_roundtrip);
        publish(reg, "tcp_probe", "(Handle Int) -> Int", 0, pg_tcp_probe);
        publish(reg, "sbuf_reset", "(Handle) -> Int", 0, pg_sbuf_reset);
        publish(reg, "sbuf_param", "(Handle Any Any) -> Int", 0, pg_sbuf_param);
        publish(reg, "encode_exec_sbuf", "(Handle Any Any Int) -> Bytes", 0, pg_encode_exec_sbuf);
        publish(reg, "tcp_exec_sbuf", "(Handle Int Int Any Any Int Any) -> Any", AURA_EXT_FIBER_AWARE, pg_tcp_exec_sbuf);
    }
#endif
    return 0;
}
