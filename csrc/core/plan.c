/* plan.c: saved plans (the column descriptions of a file as bytes, as text and parsed back), the notes area
   (building it, checking it, editing it in place) and the text of what a writer's discovery found.
   May call: everything before it (util, schema, writer, container, read_surface).
   docs/SPEC.md: 3.1.1, 5.5. Included by the unity file csrc/aura.c. */

void aura_free(void *p) { free(p); }

/* ---- Plan bytes ---------------------------------------------------------------------------------------------
   "APLN", the format version, the number of stored columns (u16), then the header fields of a file without
   metadata (bw_header): what a reader of the file runs, and nothing else. */
#define PLAN_MAGIC "APLN"

static int plan_bytes_write(const AuraSchema *s0, const AuraDerived *derived, uint8_t **plan, int64_t *len) {
    BufW w = {0};
    /* the coding alone: a fact of the rows is not a plan's (plan_version) */
    AuraSchema *s = (AuraSchema *)malloc(sizeof(AuraSchema));
    if (!s) return terr(AURA_ERR_NOMEM, "out of memory");
    memcpy(s, s0, sizeof(AuraSchema));
    s->book_flags &= (uint8_t)~AURA_BOOK_EMPTY_ROWS;
    bw_bytes(&w, PLAN_MAGIC, 4);
    bw_u8(&w, plan_version(s, derived));
    bw_u16le(&w, (uint16_t)s->num_columns);
    bw_header(&w, s, derived, NULL, 0);
    free(s);
    if (w.err) { free(w.data); return terr(AURA_ERR_NOMEM, "out of memory"); }
    *plan = w.data;
    *len = w.len;
    return AURA_OK;
}

/* A plan's bytes as a schema (allocated: free *s and *derived) */
static int plan_bytes_read(const uint8_t *plan, int64_t len, AuraSchema **s, AuraDerived **derived) {
    *s = NULL;
    *derived = NULL;
    if (!plan || len < 7 || memcmp(plan, PLAN_MAGIC, 4) != 0)
        return terr(AURA_ERR_PLAN, "not a saved plan (it does not start with the bytes 'APLN'): pass the bytes of "
                    "aura_file_plan or aura_plan_parse");
    if (plan[4] < AURA_VERSION || plan[4] > AURA_VERSION_MAX)
        return terr(AURA_ERR_PLAN, "the saved plan is of format version %d, this release writes versions %d to %d: "
                    "export it again from a file of this release", plan[4], AURA_VERSION, AURA_VERSION_MAX);
    uint32_t nc = rd16le(plan + 5);
    if (nc == 0 || nc > AURA_MAX_COLUMNS) return terr(AURA_ERR_PLAN, "the saved plan is damaged (%u columns)", nc);
    AuraSchema *sc = (AuraSchema *)calloc(1, sizeof(AuraSchema));
    if (!sc) return terr(AURA_ERR_NOMEM, "out of memory");
    sc->num_columns = nc;
    BufR r = {plan + 7, plan + len, 0};
    int rc = br_header(&r, sc, derived, NULL, NULL);
    if (rc == AURA_OK && plan_version(sc, *derived) > plan[4]) rc = AURA_ERR_PLAN;
    if (rc != AURA_OK) {
        free(sc);
        free(*derived);
        *derived = NULL;
        return rc == AURA_ERR_NOMEM ? terr(rc, "out of memory")
                                    : terr(AURA_ERR_PLAN, "the saved plan is damaged (its column descriptions do not check out)");
    }
    *s = sc;
    return AURA_OK;
}

int aura_file_plan(const AuraFile *f, uint8_t **plan, int64_t *len) {
    if (!f || !plan || !len) return AURA_ERR_ARGS;
    return plan_bytes_write(&f->schema, f->derived, plan, len);
}

int aura_writer_plan(const AuraWriter *w, uint8_t **plan, int64_t *len) {
    if (!w || !plan || !len) return AURA_ERR_ARGS;
    if (!w->finished) return terr(AURA_ERR_ARGS, "the writer's plan is known once it is finished (aura_writer_finish)");
    return plan_bytes_write(&w->schema, w->derived, plan, len);
}

/* ---- Plan text ---------------------------------------------------------------------------------------------- */
static const char *const PLAN_FLAGS[8] = {"unsigned", "nullable", "omit_when_zero", "shift_m1", "snap_clear",
                                          "exceptions", "f32", "key_stats"};
static const char *const PLAN_ROLES[AURA_ROLE_ALL] = {"none", "side", "price", "quantity", "snapshot", "message",
                                                      "level", "clear", "level_value", "time", "gap", "unknown"};
static const char *const PLAN_PROFILES[3] = {"fast", "default", "small"};
static const char *const PLAN_HOLDS[4] = {"plain", "large", "view", "dict"};
static const char *const PLAN_UNITS[4] = {"s", "ms", "us", "ns"};
static const char *const PLAN_MISSING[3] = {"null", "nan", "none"};
static const char *const PLAN_UUIDS[4] = {"lower", "upper", "hex_lower", "hex_upper"};
static const char *const PLAN_FOLLOW[4] = {"steps", "changes", "gaps", "flags"};

static void pt_puts(BufW *o, const char *s) { bw_bytes(o, s, (int64_t)strlen(s)); }
static void pt_printf(BufW *o, const char *fmt, ...) {
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    pt_puts(o, buf);
}

static int pt_bare_char(uint8_t c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-' ||
           c == '+';
}

/* A name or a byte string: bare when it is made of letters, digits, '_', '.', '+' and '-' (not first), else in double
   quotes with \\ \" and \xHH for control bytes (and for every byte above 0x7E when `binary`: text that is not UTF-8) */
static void pt_word(BufW *o, const uint8_t *s, size_t n, int binary) {
    int bare = n > 0 && s[0] != '-' && s[0] != '+';
    for (size_t k = 0; k < n && bare; k++) bare = pt_bare_char(s[k]);
    if (bare) { bw_bytes(o, s, (int64_t)n); return; }
    if (!binary && utf8_bad(s, (int64_t)n) >= 0) binary = 1;
    bw_u8(o, '"');
    for (size_t k = 0; k < n; k++) {
        uint8_t c = s[k];
        if (c == '"' || c == '\\') { bw_u8(o, '\\'); bw_u8(o, c); }
        else if (c < 0x20 || c == 0x7F || (binary && c > 0x7E)) pt_printf(o, "\\x%02x", c);
        else bw_u8(o, c);
    }
    bw_u8(o, '"');
}
static void pt_name(BufW *o, const char *name) { pt_word(o, (const uint8_t *)name, strnlen(name, AURA_MAX_NAME), 0); }

static void pt_type(BufW *o, const AuraLogical *lg) {
    uint8_t t = lg->type;
    pt_puts(o, t < AURA_T_COUNT ? LT_NAMES[t] : "?");
    if (t == AURA_T_TIMESTAMP) {
        pt_printf(o, "(%s", PLAN_UNITS[lg->unit & 3]);
        if (lg->tz[0]) { bw_u8(o, ','); pt_word(o, (const uint8_t *)lg->tz, strnlen(lg->tz, AURA_MAX_TZ), 0); }
        bw_u8(o, ')');
    } else if (t == AURA_T_TIME32 || t == AURA_T_TIME64 || t == AURA_T_DURATION) {
        pt_printf(o, "(%s)", PLAN_UNITS[lg->unit & 3]);
    } else if (t == AURA_T_DECIMAL) {
        pt_printf(o, "(%u,%u,%u)", lg->dec_precision, lg->dec_scale, lg->dec_width);
    } else if (t == AURA_T_FIXED_BINARY) {
        pt_printf(o, "(%u)", lg->fixed_width);
    }
}

static void pt_hold(BufW *o, const AuraLogical *lg) {
    if (lg->hold != AURA_HOLD_PLAIN) {
        pt_printf(o, " hold=%s", PLAN_HOLDS[lg->hold & 3]);
        if (lg->hold == AURA_HOLD_DICT)
            pt_printf(o, "(%s%s)", lg->dict_index < AURA_T_COUNT ? LT_NAMES[lg->dict_index] : "?", lg->dict_ordered ? ",ordered" : "");
    }
    if (lg->not_null) pt_puts(o, " null=never"); /* declared not null (Format 1.1) */
}

static void pt_role(BufW *o, uint8_t role) {
    if (!role) return;
    uint8_t r = role & AURA_ROLE_MASK;
    pt_printf(o, " role=%s%s%s", r < AURA_ROLE_ALL ? PLAN_ROLES[r] : "?", (role & AURA_ROLE_HIDDEN) ? ",hidden" : "",
              (role & AURA_ROLE_FOUND) ? ",found" : "");
}

/* A side value of a derived side column in its type: a number, or the text */
static void pt_side_value(BufW *o, const AuraDerived *e, int v) {
    uint8_t t = e->logical.type;
    if (t == AURA_T_BOOL) { pt_printf(o, "%u", e->value[v][0]); return; }
    if (t >= AURA_T_INT8 && t <= AURA_T_UINT64) {
        uint64_t u = 0;
        for (int q = 0; q < 8; q++) u |= (uint64_t)e->value[v][q] << (8 * q);
        if (t <= AURA_T_INT64) pt_printf(o, "%lld", (long long)(int64_t)u);
        else pt_printf(o, "%llu", (unsigned long long)u);
        return;
    }
    /* always quoted: an empty value and one that looks like a number stay text */
    bw_u8(o, '"');
    for (int k = 0; k < e->value_len[v]; k++) {
        uint8_t c = e->value[v][k];
        if (c == '"' || c == '\\') { bw_u8(o, '\\'); bw_u8(o, c); }
        else if (c < 0x20 || c > 0x7E) pt_printf(o, "\\x%02x", c);
        else bw_u8(o, c);
    }
    bw_u8(o, '"');
}

static void plan_text_write(const AuraSchema *s, const AuraDerived *derived, BufW *o) {
    pt_printf(o, "aura-plan version=%d block_rows=%u profile=%s time=", (int)plan_version(s, derived),
              s->block_target ? s->block_target : AURA_DEFAULT_BLOCK, PLAN_PROFILES[s->profile <= 2 ? s->profile : 1]);
    if (s->ts_column >= 0 && (uint32_t)s->ts_column < s->num_columns) pt_name(o, s->columns[s->ts_column].name);
    else bw_u8(o, '-');
    if (s->key_mode == AURA_KEY_GROUP_PRICE) pt_puts(o, " book=price");
    if (s->num_groups) {
        pt_puts(o, " groups=");
        for (int g = 0; g < s->num_groups; g++) {
            if (g) bw_u8(o, ',');
            pt_name(o, s->group_names[g]);
            pt_printf(o, ":%d", (int)s->group_dirs[g]);
        }
    }
    if (s->book_flags & (AURA_BOOK_NO_SNAPSHOT | AURA_BOOK_NO_TIME)) { /* not AURA_BOOK_EMPTY_ROWS: not a plan's */
        pt_puts(o, " book_flags=");
        int any = 0;
        if (s->book_flags & AURA_BOOK_NO_SNAPSHOT) { pt_puts(o, "no_snapshot"); any = 1; }
        if (s->book_flags & AURA_BOOK_NO_TIME) pt_printf(o, "%sno_time", any ? "," : "");
    }
    bw_u8(o, '\n');
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *c = &s->columns[i];
        pt_name(o, c->name);
        pt_puts(o, ": ");
        pt_type(o, &c->logical);
        pt_printf(o, " kind=%s", aura_code_name(AURA_NAME_KIND, c->phys_kind));
        if (c->scale == 255) pt_puts(o, " scale=raw");
        else if (c->scale) pt_printf(o, " scale=%u", c->scale);
        pt_printf(o, " pred=%s", aura_code_name(AURA_NAME_PRED, c->pred_op));
        if (c->ref_a != AURA_NO_COLUMN || c->ref_b != AURA_NO_COLUMN) {
            bw_u8(o, '(');
            if (c->ref_a != AURA_NO_COLUMN && c->ref_a < s->num_columns) pt_name(o, s->columns[c->ref_a].name);
            else bw_u8(o, '-');
            if (c->ref_b != AURA_NO_COLUMN && c->ref_b < s->num_columns) { bw_u8(o, ','); pt_name(o, s->columns[c->ref_b].name); }
            bw_u8(o, ')');
        }
        if (c->pred_op == AURA_OP_FOLLOW && c->pred_param) pt_printf(o, " form=%s", PLAN_FOLLOW[c->pred_param & 3]);
        else if (c->pred_op == AURA_OP_FLOAT_EXPR && c->pred_param) pt_printf(o, " form=%u", c->pred_param);
        if (c->ctx_mode != AURA_CTX_NONE || c->ctx_column != AURA_NO_COLUMN) {
            pt_printf(o, " ctx=%s", aura_code_name(AURA_NAME_CTX, c->ctx_mode));
            if (c->ctx_column != AURA_NO_COLUMN && c->ctx_column < s->num_columns) {
                bw_u8(o, '(');
                pt_name(o, s->columns[c->ctx_column].name);
                bw_u8(o, ')');
            }
        }
        if (c->column_flags) {
            pt_puts(o, " flags=");
            int any = 0;
            for (int b = 0; b < 8; b++)
                if (c->column_flags & (1u << b)) { pt_printf(o, "%s%s", any ? "," : "", PLAN_FLAGS[b]); any = 1; }
        }
        if (c->cond_column != AURA_NO_COLUMN && c->cond_column < s->num_columns) {
            pt_puts(o, " cond=");
            pt_name(o, s->columns[c->cond_column].name);
        }
        if (c->text_form == AURA_TEXT_INT) pt_puts(o, " text=int");
        else if (c->text_form == AURA_TEXT_UUID) pt_printf(o, " text=uuid(%s)", PLAN_UUIDS[c->text_arg & 3]);
        else if (c->text_form == AURA_TEXT_TEMPLATE) {
            pt_puts(o, " text=template(");
            bw_u8(o, '"');
            for (int k = 0; k < c->text_arg && k < 64; k++) {
                uint8_t ch = c->text_lit[k];
                if (ch == '"' || ch == '\\') { bw_u8(o, '\\'); bw_u8(o, ch); }
                else if (ch < 0x20 || ch > 0x7E) pt_printf(o, "\\x%02x", ch);
                else bw_u8(o, ch);
            }
            bw_u8(o, '"');
            for (int d = 0; d < c->text_ndig && d < 18; d++) pt_printf(o, ",%u", c->text_pos[d]);
            bw_u8(o, ')');
        }
        if (c->axis) pt_printf(o, " axis=%u", c->axis);
        pt_role(o, c->role);
        pt_hold(o, &c->logical);
        pt_printf(o, " pos=%u\n", c->position);
    }
    for (uint32_t k = 0; k < s->num_derived && derived; k++) {
        const AuraDerived *e = &derived[k];
        pt_puts(o, "derived ");
        pt_name(o, e->name);
        pt_puts(o, ": ");
        pt_type(o, &e->logical);
        pt_role(o, e->role);
        pt_hold(o, &e->logical);
        pt_printf(o, " pos=%u", e->position);
        if ((e->role & AURA_ROLE_MASK) == AURA_ROLE_SIDE) {
            pt_puts(o, " values=");
            pt_side_value(o, e, 0);
            bw_u8(o, ',');
            pt_side_value(o, e, 1);
        } else {
            pt_puts(o, " column=");
            if (e->column < s->num_columns) pt_name(o, s->columns[e->column].name);
            else bw_u8(o, '-');
            pt_printf(o, " group=%u level=%u missing=%s", e->group, e->level, PLAN_MISSING[e->missing <= 2 ? e->missing : 0]);
        }
        bw_u8(o, '\n');
    }
}

int aura_plan_text(const uint8_t *plan, int64_t len, char **text) {
    g_last_error[0] = 0;
    if (!text) return AURA_ERR_ARGS;
    *text = NULL;
    AuraSchema *s;
    AuraDerived *d;
    int rc = plan_bytes_read(plan, len, &s, &d);
    if (rc != AURA_OK) return rc;
    /* the text refers to columns by name: a plan whose stored columns share a name (no writer makes one; a reader
       takes such a file) has no text */
    for (uint32_t i = 1; i < s->num_columns; i++)
        for (uint32_t j = 0; j < i; j++)
            if (!strcmp(s->columns[i].name, s->columns[j].name)) {
                rc = terr(AURA_ERR_PLAN, "the plan has two columns named '%s': a plan text names every column once", s->columns[i].name);
                free(s);
                free(d);
                return rc;
            }
    BufW o = {0};
    plan_text_write(s, d, &o);
    bw_u8(&o, 0);
    free(s);
    free(d);
    if (o.err) { free(o.data); return terr(AURA_ERR_NOMEM, "out of memory"); }
    *text = (char *)o.data;
    return AURA_OK;
}

/* ---- Parsing the text ------------------------------------------------------------------------------------- */
typedef struct {
    const char *p, *end; /* the rest of the current line */
    int line;
    int failed;
} PT;

static int pt_fail(PT *t, const char *fmt, ...) {
    if (t->failed) return 0;
    char buf[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    terr(AURA_ERR_PLAN, "plan text line %d: %s", t->line, buf);
    t->failed = 1;
    return 0;
}
static void pt_sp(PT *t) { while (t->p < t->end && (*t->p == ' ' || *t->p == '\t')) t->p++; }
static int pt_peek(const PT *t) { return t->p < t->end ? (uint8_t)*t->p : -1; }
static int pt_eat(PT *t, char c) {
    if (t->p < t->end && *t->p == c) { t->p++; return 1; }
    return 0;
}
static int pt_hex(int c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* One word: bare or quoted, into buf (at most cap - 1 bytes, NUL-terminated; may hold NUL bytes when quoted).
   *quoted tells which. 0 when there is none or it does not fit. */
static int pt_get(PT *t, uint8_t *buf, size_t cap, size_t *len, int *quoted) {
    size_t n = 0;
    if (quoted) *quoted = 0;
    if (pt_peek(t) == '"') {
        t->p++;
        if (quoted) *quoted = 1;
        for (;;) {
            if (t->p >= t->end) return pt_fail(t, "a quoted word does not end");
            uint8_t c = (uint8_t)*t->p++;
            if (c == '"') break;
            if (c == '\\') {
                if (t->p >= t->end) return pt_fail(t, "a quoted word does not end");
                c = (uint8_t)*t->p++;
                if (c == 'x') {
                    int h = t->end - t->p >= 2 ? pt_hex(t->p[0]) : -1, l = h >= 0 ? pt_hex(t->p[1]) : -1;
                    if (l < 0) return pt_fail(t, "\\x needs two hex digits");
                    c = (uint8_t)(h * 16 + l);
                    t->p += 2;
                } else if (c != '"' && c != '\\') {
                    return pt_fail(t, "unknown escape \\%c (the escapes are \\\\ \\\" and \\xHH)", c);
                }
            }
            if (n + 1 >= cap) return pt_fail(t, "a word is longer than %zu bytes", cap - 1);
            buf[n++] = c;
        }
    } else {
        while (t->p < t->end && pt_bare_char((uint8_t)*t->p)) {
            if (n + 1 >= cap) return pt_fail(t, "a word is longer than %zu bytes", cap - 1);
            buf[n++] = (uint8_t)*t->p++;
        }
        if (n == 0) return pt_fail(t, "expected a word at '%.20s'", t->p < t->end ? t->p : "(end of line)");
    }
    buf[n] = 0;
    if (len) *len = n;
    return 1;
}

static int pt_index(const char *w, const char *const *list, int n) {
    for (int k = 0; k < n; k++) if (!strcmp(w, list[k])) return k;
    return -1;
}

static int pt_uint(PT *t, const char *w, uint64_t max, uint64_t *out, const char *what) {
    uint64_t v = 0;
    if (!*w) return pt_fail(t, "%s: expected a number", what);
    for (const char *q = w; *q; q++) {
        if (*q < '0' || *q > '9' || v > (UINT64_MAX - 9) / 10) return pt_fail(t, "%s: '%s' is not a number", what, w);
        v = v * 10 + (uint64_t)(*q - '0');
    }
    if (v > max) return pt_fail(t, "%s: %s is above %llu", what, w, (unsigned long long)max);
    *out = v;
    return 1;
}

/* A column name (1 .. AURA_MAX_NAME - 1 bytes, no NUL) */
static int pt_colname(PT *t, char *out) {
    uint8_t buf[AURA_MAX_NAME];
    size_t n;
    if (!pt_get(t, buf, sizeof buf, &n, NULL)) return pt_fail(t, "expected a column name of at most %d bytes", AURA_MAX_NAME - 1);
    if (n == 0 || memchr(buf, 0, n)) return pt_fail(t, "a column name is empty or holds a NUL byte");
    memcpy(out, buf, n + 1);
    return 1;
}

static int pt_parse_type(PT *t, AuraLogical *lg) {
    uint8_t w[80];
    memset(lg, 0, sizeof *lg);
    if (!pt_get(t, w, sizeof w, NULL, NULL)) return 0;
    int ty = pt_index((const char *)w, LT_NAMES, AURA_T_COUNT);
    if (ty < 0) return pt_fail(t, "unknown type '%s'", w);
    lg->type = (uint8_t)ty;
    uint64_t v;
    if (ty == AURA_T_TIMESTAMP || ty == AURA_T_TIME32 || ty == AURA_T_TIME64 || ty == AURA_T_DURATION) {
        if (!pt_eat(t, '(') || !pt_get(t, w, sizeof w, NULL, NULL)) return pt_fail(t, "%s needs its unit: %s(ns)", LT_NAMES[ty], LT_NAMES[ty]);
        int u = pt_index((const char *)w, PLAN_UNITS, 4);
        if (u < 0) return pt_fail(t, "unknown time unit '%s' (s, ms, us, ns)", w);
        lg->unit = (uint8_t)u;
        if (ty == AURA_T_TIMESTAMP && pt_eat(t, ',')) {
            size_t n;
            if (!pt_get(t, w, sizeof w, &n, NULL)) return 0;
            if (n > AURA_MAX_TZ || memchr(w, 0, n)) return pt_fail(t, "a time zone name is at most %d bytes", AURA_MAX_TZ);
            memcpy(lg->tz, w, n);
        }
        if (!pt_eat(t, ')')) return pt_fail(t, "expected ')' after the type's parameters");
    } else if (ty == AURA_T_DECIMAL) {
        uint64_t prm[3];
        if (!pt_eat(t, '(')) return pt_fail(t, "decimal needs (precision,scale,width)");
        for (int k = 0; k < 3; k++) {
            if (k && !pt_eat(t, ',')) return pt_fail(t, "decimal needs (precision,scale,width)");
            if (!pt_get(t, w, sizeof w, NULL, NULL) || !pt_uint(t, (const char *)w, 255, &prm[k], "decimal")) return 0;
        }
        if (!pt_eat(t, ')')) return pt_fail(t, "expected ')' after the type's parameters");
        lg->dec_precision = (uint8_t)prm[0];
        lg->dec_scale = (uint8_t)prm[1];
        lg->dec_width = (uint8_t)prm[2];
    } else if (ty == AURA_T_FIXED_BINARY) {
        if (!pt_eat(t, '(') || !pt_get(t, w, sizeof w, NULL, NULL) || !pt_uint(t, (const char *)w, 1u << 24, &v, "fixed_binary") ||
            !pt_eat(t, ')'))
            return pt_fail(t, "fixed_binary needs its width: fixed_binary(20)");
        lg->fixed_width = (uint32_t)v;
    }
    return 1;
}

/* role=<role>[,hidden][,found] */
static int pt_parse_role(PT *t, uint8_t *role) {
    uint8_t w[40];
    if (!pt_get(t, w, sizeof w, NULL, NULL)) return 0;
    int r = pt_index((const char *)w, PLAN_ROLES, AURA_ROLE_ALL);
    if (r < 0) return pt_fail(t, "unknown role '%s'", w);
    *role = (uint8_t)r;
    while (pt_eat(t, ',')) {
        if (!pt_get(t, w, sizeof w, NULL, NULL)) return 0;
        if (!strcmp((const char *)w, "hidden")) *role |= AURA_ROLE_HIDDEN;
        else if (!strcmp((const char *)w, "found")) *role |= AURA_ROLE_FOUND;
        else return pt_fail(t, "unknown role word '%s' (hidden, found)", w);
    }
    return 1;
}

static int pt_parse_hold(PT *t, AuraLogical *lg) {
    uint8_t w[40];
    if (!pt_get(t, w, sizeof w, NULL, NULL)) return 0;
    int h = pt_index((const char *)w, PLAN_HOLDS, 4);
    if (h < 0) return pt_fail(t, "unknown hold '%s' (plain, large, view, dict)", w);
    lg->hold = (uint8_t)h;
    if (h == AURA_HOLD_DICT) {
        if (!pt_eat(t, '(') || !pt_get(t, w, sizeof w, NULL, NULL)) return pt_fail(t, "hold=dict needs its index type: dict(int32)");
        int it = pt_index((const char *)w, LT_NAMES, AURA_T_COUNT);
        if (it < 0) return pt_fail(t, "unknown dictionary index type '%s'", w);
        lg->dict_index = (uint8_t)it;
        if (pt_eat(t, ',')) {
            if (!pt_get(t, w, sizeof w, NULL, NULL) || strcmp((const char *)w, "ordered")) return pt_fail(t, "expected 'ordered'");
            lg->dict_ordered = 1;
        }
        if (!pt_eat(t, ')')) return pt_fail(t, "expected ')'");
    }
    return 1;
}

/* The number of the column named `name` among the first n columns of s, or -1 */
static int32_t pt_find(const AuraSchema *s, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(s->columns[i].name, name)) return (int32_t)i;
    return -1;
}

/* A reference by name to a column stored before column i ('-': none) */
static int pt_ref(PT *t, const AuraSchema *s, uint32_t i, uint16_t *out, const char *what) {
    if (pt_peek(t) == '-') { t->p++; *out = AURA_NO_COLUMN; return 1; }
    char nm[AURA_MAX_NAME];
    if (!pt_colname(t, nm)) return 0;
    int32_t c = pt_find(s, i, nm);
    if (c < 0)
        return pt_fail(t, "column '%s': its %s '%s' is not a column stored before it (a column refers only to columns on "
                       "earlier lines)", s->columns[i].name, what, nm);
    *out = (uint16_t)c;
    return 1;
}

static int pt_column_line(PT *t, AuraSchema *s, const char *name) {
    uint32_t i = s->num_columns;
    if (i >= AURA_MAX_COLUMNS) return pt_fail(t, "more than %d columns", AURA_MAX_COLUMNS);
    if (pt_find(s, i, name) >= 0) return pt_fail(t, "column '%s' is described twice", name);
    AuraColumn *c = &s->columns[i];
    memset(c, 0, sizeof *c);
    memcpy(c->name, name, strlen(name) + 1);
    c->ref_a = c->ref_b = c->ctx_column = c->cond_column = AURA_NO_COLUMN;
    pt_sp(t);
    if (!pt_parse_type(t, &c->logical)) return 0;
    int have_kind = 0, have_pred = 0, have_pos = 0;
    uint8_t w[80];
    for (;;) {
        pt_sp(t);
        if (t->p >= t->end) break;
        uint8_t key[24];
        if (!pt_get(t, key, sizeof key, NULL, NULL) || !pt_eat(t, '=')) return pt_fail(t, "column '%s': expected key=value", name);
        const char *k = (const char *)key;
        uint64_t v;
        if (!strcmp(k, "kind")) {
            static const char *const kinds[] = {"int64", "float64", "bool", "bytes16", "str"};
            int q = pt_get(t, w, sizeof w, NULL, NULL) ? pt_index((const char *)w, kinds, 5) : -1;
            if (q < 0) return pt_fail(t, "column '%s': unknown kind (int64, float64, bool, bytes16, str)", name);
            c->phys_kind = (uint8_t)q;
            have_kind = 1;
        } else if (!strcmp(k, "scale")) {
            if (!pt_get(t, w, sizeof w, NULL, NULL)) return 0;
            if (!strcmp((const char *)w, "raw")) c->scale = 255;
            else if (pt_uint(t, (const char *)w, 18, &v, "scale")) c->scale = (uint8_t)v;
            else return 0;
        } else if (!strcmp(k, "pred")) {
            if (!pt_get(t, w, sizeof w, NULL, NULL)) return 0;
            int op = -1;
            for (int q = 0; q <= AURA_OP_FOLLOW; q++) if (!strcmp((const char *)w, aura_code_name(AURA_NAME_PRED, q))) op = q;
            if (op < 0) return pt_fail(t, "column '%s': unknown predictor '%s'", name, w);
            c->pred_op = (uint8_t)op;
            if (pt_eat(t, '(')) {
                if (!pt_ref(t, s, i, &c->ref_a, "reference")) return 0;
                if (pt_eat(t, ',') && !pt_ref(t, s, i, &c->ref_b, "reference")) return 0;
                if (!pt_eat(t, ')')) return pt_fail(t, "column '%s': expected ')' after the predictor's references", name);
            }
            have_pred = 1;
        } else if (!strcmp(k, "form")) {
            if (!pt_get(t, w, sizeof w, NULL, NULL)) return 0;
            int q = pt_index((const char *)w, PLAN_FOLLOW, 4);
            if (q >= 0) c->pred_param = (uint8_t)q;
            else if (pt_uint(t, (const char *)w, FEXPR_KERNELS - 1, &v, "form")) c->pred_param = (uint8_t)v;
            else return 0;
        } else if (!strcmp(k, "ctx")) {
            if (!pt_get(t, w, sizeof w, NULL, NULL)) return 0;
            int cm = -1;
            for (int q = 0; q <= AURA_CTX_PRICE_PATH5; q++) if (!strcmp((const char *)w, aura_code_name(AURA_NAME_CTX, q))) cm = q;
            if (cm < 0) return pt_fail(t, "column '%s': unknown context '%s'", name, w);
            c->ctx_mode = (uint8_t)cm;
            if (pt_eat(t, '(')) {
                if (!pt_ref(t, s, i, &c->ctx_column, "context column") || !pt_eat(t, ')'))
                    return pt_fail(t, "column '%s': expected ')' after the context column", name);
            }
        } else if (!strcmp(k, "flags")) {
            do {
                int q = pt_get(t, w, sizeof w, NULL, NULL) ? pt_index((const char *)w, PLAN_FLAGS, 8) : -1;
                if (q < 0) return pt_fail(t, "column '%s': unknown flag (unsigned, nullable, omit_when_zero, shift_m1, "
                                          "snap_clear, exceptions, f32, key_stats)", name);
                c->column_flags |= (uint8_t)(1u << q);
            } while (pt_eat(t, ','));
        } else if (!strcmp(k, "cond")) {
            if (!pt_ref(t, s, i, &c->cond_column, "condition column")) return 0;
        } else if (!strcmp(k, "text")) {
            if (!pt_get(t, w, sizeof w, NULL, NULL)) return 0;
            if (!strcmp((const char *)w, "int")) c->text_form = AURA_TEXT_INT;
            else if (!strcmp((const char *)w, "uuid")) {
                int q = pt_eat(t, '(') && pt_get(t, w, sizeof w, NULL, NULL) ? pt_index((const char *)w, PLAN_UUIDS, 4) : -1;
                if (q < 0 || !pt_eat(t, ')')) return pt_fail(t, "column '%s': text=uuid(lower|upper|hex_lower|hex_upper)", name);
                c->text_form = AURA_TEXT_UUID;
                c->text_arg = (uint8_t)q;
            } else if (!strcmp((const char *)w, "template")) {
                size_t n = 0;
                int quoted = 0;
                if (!pt_eat(t, '(') || !pt_get(t, w, 66, &n, &quoted) || !quoted || n < 1 || n > 64)
                    return pt_fail(t, "column '%s': text=template(\"layout\",digit positions...) with a layout of 1 .. 64 bytes", name);
                c->text_form = AURA_TEXT_TEMPLATE;
                c->text_arg = (uint8_t)n;
                memcpy(c->text_lit, w, n);
                while (pt_eat(t, ',')) {
                    if (c->text_ndig >= 18) return pt_fail(t, "column '%s': more than 18 digit positions", name);
                    if (!pt_get(t, w, sizeof w, NULL, NULL) || !pt_uint(t, (const char *)w, 63, &v, "digit position")) return 0;
                    c->text_pos[c->text_ndig++] = (uint8_t)v;
                }
                if (!pt_eat(t, ')')) return pt_fail(t, "column '%s': expected ')' after the template", name);
            } else {
                return pt_fail(t, "column '%s': unknown text form '%s' (int, uuid, template)", name, w);
            }
        } else if (!strcmp(k, "axis")) {
            if (!pt_get(t, w, sizeof w, NULL, NULL) || !pt_uint(t, (const char *)w, 1, &v, "axis")) return 0;
            c->axis = (uint8_t)v;
        } else if (!strcmp(k, "role")) {
            if (!pt_parse_role(t, &c->role)) return 0;
        } else if (!strcmp(k, "null")) {
            if (!pt_get(t, w, sizeof w, NULL, NULL) || strcmp((const char *)w, "never")) return pt_fail(t, "null=never is the one form");
            c->logical.not_null = 1;
        } else if (!strcmp(k, "hold")) {
            if (!pt_parse_hold(t, &c->logical)) return 0;
        } else if (!strcmp(k, "pos")) {
            if (!pt_get(t, w, sizeof w, NULL, NULL) || !pt_uint(t, (const char *)w, 2 * AURA_MAX_COLUMNS - 1, &v, "pos")) return 0;
            c->position = (uint32_t)v;
            have_pos = 1;
        } else {
            return pt_fail(t, "column '%s': unknown field '%s'", name, k);
        }
    }
    if (!have_kind || !have_pred || !have_pos) return pt_fail(t, "column '%s': kind=, pred= and pos= are needed", name);
    s->num_columns = i + 1;
    return 1;
}

static int pt_derived_line(PT *t, const AuraSchema *s, AuraDerived **derived, uint32_t *nd) {
    if (*nd >= AURA_MAX_COLUMNS) return pt_fail(t, "more than %d derived columns", AURA_MAX_COLUMNS);
    AuraDerived *nw = (AuraDerived *)realloc(*derived, sizeof(AuraDerived) * (size_t)(*nd + 1));
    if (!nw) { terr(AURA_ERR_NOMEM, "out of memory"); t->failed = 1; return 0; }
    *derived = nw;
    AuraDerived *e = &nw[*nd];
    memset(e, 0, sizeof *e);
    pt_sp(t);
    if (!pt_colname(t, e->name) || !pt_eat(t, ':')) return pt_fail(t, "expected 'derived <name>: <type> ...'");
    pt_sp(t);
    if (!pt_parse_type(t, &e->logical)) return 0;
    uint8_t w[2 * AURA_MAX_NAME];
    int have_pos = 0;
    for (;;) {
        pt_sp(t);
        if (t->p >= t->end) break;
        uint8_t key[24];
        if (!pt_get(t, key, sizeof key, NULL, NULL) || !pt_eat(t, '=')) return pt_fail(t, "derived column '%s': expected key=value", e->name);
        const char *k = (const char *)key;
        uint64_t v;
        if (!strcmp(k, "role")) {
            if (!pt_parse_role(t, &e->role)) return 0;
        } else if (!strcmp(k, "null")) {
            if (!pt_get(t, w, sizeof w, NULL, NULL) || strcmp((const char *)w, "never")) return pt_fail(t, "null=never is the one form");
            e->logical.not_null = 1;
        } else if (!strcmp(k, "hold")) {
            if (!pt_parse_hold(t, &e->logical)) return 0;
        } else if (!strcmp(k, "pos")) {
            if (!pt_get(t, w, sizeof w, NULL, NULL) || !pt_uint(t, (const char *)w, 2 * AURA_MAX_COLUMNS - 1, &v, "pos")) return 0;
            e->position = (uint32_t)v;
            have_pos = 1;
        } else if (!strcmp(k, "values")) {
            uint8_t ty = e->logical.type;
            for (int q = 0; q < 2; q++) {
                if (q && !pt_eat(t, ',')) return pt_fail(t, "derived column '%s': values=<bid value>,<ask value>", e->name);
                size_t n = 0;
                int quoted = 0, neg = 0;
                if (ty == AURA_T_BOOL || (ty >= AURA_T_INT8 && ty <= AURA_T_UINT64)) {
                    if (pt_peek(t) == '-') { neg = 1; t->p++; }
                    if (!pt_get(t, w, sizeof w, NULL, NULL) ||
                        !pt_uint(t, (const char *)w, neg ? (uint64_t)INT64_MAX + 1 : UINT64_MAX, &v, "side value")) return 0;
                    if (neg) v = 0 - v;
                    if (ty == AURA_T_BOOL) { e->value_len[q] = 1; e->value[q][0] = (uint8_t)v; }
                    else { e->value_len[q] = 8; for (int b = 0; b < 8; b++) e->value[q][b] = (uint8_t)(v >> (8 * b)); }
                } else {
                    if (!pt_get(t, w, AURA_MAX_NAME, &n, &quoted) || !quoted)
                        return pt_fail(t, "derived column '%s': a side value of text is quoted and at most %d bytes", e->name,
                                       AURA_MAX_NAME - 1);
                    e->value_len[q] = (uint8_t)n;
                    memcpy(e->value[q], w, n);
                }
            }
        } else if (!strcmp(k, "column")) {
            char nm[AURA_MAX_NAME];
            if (!pt_colname(t, nm)) return 0;
            int32_t c = pt_find(s, s->num_columns, nm);
            if (c < 0) return pt_fail(t, "derived column '%s': '%s' is not a stored column", e->name, nm);
            e->column = (uint16_t)c;
        } else if (!strcmp(k, "group")) {
            if (!pt_get(t, w, sizeof w, NULL, NULL) || !pt_uint(t, (const char *)w, 1, &v, "group")) return 0;
            e->group = (uint8_t)v;
        } else if (!strcmp(k, "level")) {
            if (!pt_get(t, w, sizeof w, NULL, NULL) || !pt_uint(t, (const char *)w, AURA_MAX_MSG_LEVELS - 1, &v, "level")) return 0;
            e->level = (uint32_t)v;
        } else if (!strcmp(k, "missing")) {
            int q = pt_get(t, w, sizeof w, NULL, NULL) ? pt_index((const char *)w, PLAN_MISSING, 3) : -1;
            if (q < 0) return pt_fail(t, "derived column '%s': missing=null|nan|none", e->name);
            e->missing = (uint8_t)q;
        } else {
            return pt_fail(t, "derived column '%s': unknown field '%s'", e->name, k);
        }
    }
    if (!have_pos) return pt_fail(t, "derived column '%s': pos= is needed", e->name);
    (*nd)++;
    return 1;
}

/* The first line: aura-plan version=N block_rows=N profile=P time=<column>|- [book=price] [groups=a:-1,b:1]
   [book_flags=...]; the time column is resolved once the columns are known (*ts_name) */
static int pt_first_line(PT *t, AuraSchema *s, char *ts_name, int *has_ts) {
    uint8_t w[80];
    int have = 0;
    for (;;) {
        pt_sp(t);
        if (t->p >= t->end) break;
        uint8_t key[24];
        if (!pt_get(t, key, sizeof key, NULL, NULL) || !pt_eat(t, '=')) return pt_fail(t, "expected key=value");
        const char *k = (const char *)key;
        uint64_t v;
        if (!strcmp(k, "version")) {
            if (!pt_get(t, w, sizeof w, NULL, NULL) || !pt_uint(t, (const char *)w, 255, &v, "version")) return 0;
            if (v < AURA_VERSION || v > AURA_VERSION_MAX)
                return pt_fail(t, "the plan is of format version %llu, this release writes versions %d to %d: export it "
                               "again from a file of this release", (unsigned long long)v, AURA_VERSION, AURA_VERSION_MAX);
            have |= 1;
        } else if (!strcmp(k, "block_rows")) {
            if (!pt_get(t, w, sizeof w, NULL, NULL) || !pt_uint(t, (const char *)w, 1u << 24, &v, "block_rows")) return 0;
            if (v < 1) return pt_fail(t, "block_rows is 1 .. 2^24");
            s->block_target = (uint32_t)v;
            have |= 2;
        } else if (!strcmp(k, "profile")) {
            int q = pt_get(t, w, sizeof w, NULL, NULL) ? pt_index((const char *)w, PLAN_PROFILES, 3) : -1;
            if (q < 0) return pt_fail(t, "unknown profile (fast, default, small)");
            s->profile = (uint8_t)q;
            have |= 4;
        } else if (!strcmp(k, "time")) {
            if (pt_peek(t) == '-') { t->p++; *has_ts = 0; }
            else if (pt_colname(t, ts_name)) *has_ts = 1;
            else return 0;
            have |= 8;
        } else if (!strcmp(k, "book")) {
            if (!pt_get(t, w, sizeof w, NULL, NULL) || strcmp((const char *)w, "price")) return pt_fail(t, "book=price is the one book type");
            s->key_mode = AURA_KEY_GROUP_PRICE;
        } else if (!strcmp(k, "groups")) {
            do {
                if (s->num_groups >= AURA_MAX_GROUPS) return pt_fail(t, "more than %d groups", AURA_MAX_GROUPS);
                int g = s->num_groups, neg = 0;
                if (!pt_colname(t, s->group_names[g]) || !pt_eat(t, ':')) return pt_fail(t, "groups=<name>:<direction>,...");
                if (pt_peek(t) == '-') { neg = 1; t->p++; }
                /* -1 descending, 1 ascending; any int8 is a direction a file may hold (7.3) */
                if (!pt_get(t, w, sizeof w, NULL, NULL) || !pt_uint(t, (const char *)w, neg ? 128 : 127, &v, "group direction")) return 0;
                s->group_dirs[g] = (int8_t)(neg ? -(int)v : (int)v);
                s->num_groups++;
            } while (pt_eat(t, ','));
        } else if (!strcmp(k, "book_flags")) {
            do {
                if (!pt_get(t, w, sizeof w, NULL, NULL)) return 0;
                if (!strcmp((const char *)w, "no_snapshot")) s->book_flags |= AURA_BOOK_NO_SNAPSHOT;
                else if (!strcmp((const char *)w, "no_time")) s->book_flags |= AURA_BOOK_NO_TIME;
                else return pt_fail(t, "unknown book flag '%s' (no_snapshot, no_time)", w);
            } while (pt_eat(t, ','));
        } else {
            return pt_fail(t, "unknown field '%s'", k);
        }
    }
    if (have != 15) return pt_fail(t, "the first line needs version=, block_rows=, profile= and time=");
    return 1;
}

int aura_plan_parse(const char *text, uint8_t **plan, int64_t *len) {
    g_last_error[0] = 0;
    if (!text || !plan || !len) return AURA_ERR_ARGS;
    *plan = NULL;
    *len = 0;
    AuraSchema *s = (AuraSchema *)calloc(1, sizeof(AuraSchema));
    AuraDerived *derived = NULL;
    uint32_t nd = 0;
    if (!s) return terr(AURA_ERR_NOMEM, "out of memory");
    s->ts_column = -1;
    char ts_name[AURA_MAX_NAME] = "";
    int has_ts = 0, first = 1, rc = AURA_ERR_PLAN;
    PT t = {text, text, 0, 0};
    const char *cur = text, *end = text + strlen(text);
    while (cur < end) {
        const char *nl = memchr(cur, '\n', (size_t)(end - cur));
        t.p = cur;
        t.end = nl ? nl : end;
        t.line++;
        cur = nl ? nl + 1 : end;
        if (t.end > t.p && t.end[-1] == '\r') t.end--;
        pt_sp(&t);
        if (t.p >= t.end || *t.p == '#') continue; /* an empty line, a comment */
        if (first) {
            uint8_t w[16];
            if (!pt_get(&t, w, sizeof w, NULL, NULL) || strcmp((const char *)w, "aura-plan") || pt_peek(&t) == ':') {
                pt_fail(&t, "a plan text starts with the line 'aura-plan version=%d block_rows=... profile=... time=...'",
                        AURA_VERSION);
                goto done;
            }
            if (!pt_first_line(&t, s, ts_name, &has_ts)) goto done;
            first = 0;
        } else if (t.end - t.p > 8 && !memcmp(t.p, "derived ", 8)) {
            t.p += 8;
            if (!pt_derived_line(&t, s, &derived, &nd)) goto done;
        } else {
            char nm[AURA_MAX_NAME];
            if (!pt_colname(&t, nm) || !pt_eat(&t, ':')) { pt_fail(&t, "expected '<column name>: <type> kind=... pred=... pos=N'"); goto done; }
            if (nd) { pt_fail(&t, "the derived columns come after every stored column"); goto done; }
            if (!pt_column_line(&t, s, nm)) goto done;
        }
    }
    if (first) { t.line = 1; pt_fail(&t, "the plan text is empty (no 'aura-plan' line)"); goto done; }
    if (s->num_columns == 0) { pt_fail(&t, "the plan describes no column"); goto done; }
    if (has_ts) {
        int32_t c = pt_find(s, s->num_columns, ts_name);
        if (c < 0) { t.line = 1; pt_fail(&t, "the time column '%s' is not a column of the plan", ts_name); goto done; }
        s->ts_column = c;
    }
    s->num_derived = (uint16_t)nd;
    for (uint32_t i = 0; i < s->num_columns; i++) { /* the names of the rules most often broken by hand */
        const AuraColumn *c = &s->columns[i];
        if (col_has_places(c) && (c->scale > c->logical.dec_scale || !(c->column_flags & AURA_COL_EXCEPTIONS))) {
            terr(AURA_ERR_PLAN, "plan text: column '%s': a decimal's scale= is the scale of its type (%u), or less with "
                 "the flag exceptions", c->name, c->logical.dec_scale);
            goto done;
        }
        if (c->pred_op == AURA_OP_FLIP && c->phys_kind != AURA_KIND_BOOL) {
            terr(AURA_ERR_PLAN, "plan text: column '%s': the predictor flip is for kind=bool columns", c->name);
            goto done;
        }
        /* form= is the planned form of a follow (four of them) or a float_expr column; a file stores it for those */
        if (c->pred_param && c->pred_op != AURA_OP_FOLLOW && c->pred_op != AURA_OP_FLOAT_EXPR) {
            terr(AURA_ERR_PLAN, "plan text: column '%s': form= goes with pred=follow or pred=float_expr, not with pred=%s",
                 c->name, aura_code_name(AURA_NAME_PRED, c->pred_op));
            goto done;
        }
        if (c->pred_op == AURA_OP_FOLLOW && c->pred_param >= 4) {
            terr(AURA_ERR_PLAN, "plan text: column '%s': form=%u is not a form of follow (steps, changes, gaps, flags)",
                 c->name, c->pred_param);
            goto done;
        }
    }
    if (validate_schema(s) != AURA_OK) {
        terr(AURA_ERR_PLAN, "plan text: the columns do not form a valid plan: %s (the rules are in docs/SPEC.md 3.4)",
             g_schema_why[0] ? g_schema_why : "the schema does not hold");
        goto done;
    }
    if (validate_derived(s, derived, nd) != AURA_OK) {
        terr(AURA_ERR_PLAN, "plan text: the derived lines do not fit the book's columns (positions, names, the side's "
             "two values, or the level columns of a wide snapshot table; docs/SPEC.md 7.9)");
        goto done;
    }
    rc = plan_bytes_write(s, derived, plan, len);
    if (rc == AURA_OK) {
        /* what parses is a plan every other call takes: read the bytes back as a writer or aura_plan_text would */
        AuraSchema *back = NULL;
        AuraDerived *back_derived = NULL;
        if (plan_bytes_read(*plan, *len, &back, &back_derived) != AURA_OK) {
            free(*plan);
            *plan = NULL;
            *len = 0;
            rc = terr(AURA_ERR_PLAN, "plan text: the columns do not form a valid plan (docs/SPEC.md 3.3, 3.4)");
        }
        free(back);
        free(back_derived);
    }
done:
    free(s);
    free(derived);
    return rc;
}

/* ---- Notes area (docs/SPEC.md 3.1.1) -------------------------------------------------------------------------- */
/* NULL when the description fits the notes area, else why it does not */
static const char *description_check(const char *d) {
    if (!d) return NULL;
    size_t n = strlen(d);
    if (n > AURA_MAX_DESCRIPTION) return "the description is longer than 160 bytes of UTF-8";
    if (utf8_bad((const uint8_t *)d, (int64_t)n) >= 0) return "the description is not UTF-8";
    for (size_t k = 0; k < n; k++)
        if ((uint8_t)d[k] < 0x20 || d[k] == 0x7F) return "the description is one line: no line breaks or control characters";
    return NULL;
}

/* Days since 1970-01-01 as a civil date (the proleptic Gregorian calendar) */
static void civil_from_days(int64_t z, int64_t *y, unsigned *m, unsigned *d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (int64_t)yoe + era * 400 + (*m <= 2);
}

/* A stored time of the time column as text: ISO 8601 in UTC for a timestamp or a date, else the number */
static void notes_time(char *buf, size_t cap, const AuraColumn *col, int64_t v) {
    const AuraLogical *lg = &col->logical;
    static const int64_t per[4] = {1, 1000, 1000000, 1000000000};
    int64_t days, sub = 0, secs = 0, y;
    unsigned m, d;
    int digits = 0;
    if (col->phys_kind == AURA_KIND_FLOAT64 && col->scale <= 18) {
        if (col->scale == 0) { snprintf(buf, cap, "%lld", (long long)v); return; }
        uint64_t u = v < 0 ? 0ULL - (uint64_t)v : (uint64_t)v;
        uint64_t p = P10U[col->scale];
        snprintf(buf, cap, "%s%llu.%0*llu", v < 0 ? "-" : "", (unsigned long long)(u / p),
                 (int)col->scale, (unsigned long long)(u % p));
        return;
    }
    if (lg->type == AURA_T_DATE32) days = v;
    else if (lg->type == AURA_T_TIMESTAMP || lg->type == AURA_T_DATE64) {
        int u = lg->type == AURA_T_DATE64 ? 1 : (lg->unit & 3);
        int64_t s = v / per[u];
        sub = v % per[u];
        if (sub < 0) { sub += per[u]; s--; }
        days = s / 86400;
        secs = s % 86400;
        if (secs < 0) { secs += 86400; days--; }
        digits = 3 * u;
    } else { snprintf(buf, cap, "%lld", (long long)v); return; }
    civil_from_days(days, &y, &m, &d);
    if (y < 0 || y > 9999) { snprintf(buf, cap, "%lld", (long long)v); return; }
    int n = snprintf(buf, cap, "%04lld-%02u-%02u", (long long)y, m, d);
    if (lg->type == AURA_T_DATE32 || n < 0 || (size_t)n >= cap) return;
    n += snprintf(buf + n, cap - (size_t)n, "T%02d:%02d:%02d", (int)(secs / 3600), (int)(secs / 60 % 60), (int)(secs % 60));
    if (digits && (size_t)n < cap) n += snprintf(buf + n, cap - (size_t)n, ".%0*lld", digits, (long long)sub);
    if ((size_t)n < cap) snprintf(buf + n, cap - (size_t)n, "Z");
}

/* One line into the block at *at if it fits whole before `lim` (cut: the line may be shortened to fit, at a UTF-8
   character boundary, ending in "..."); returns whether it was written */
static int notes_line(uint8_t *out, size_t *at, size_t lim, const char *line, int cut) {
    size_t n = strlen(line);
    if (*at + n + 1 > lim) {
        if (!cut || *at + 16 > lim) return 0;
        n = lim - *at - 4;
        while (n > 0 && ((uint8_t)line[n] & 0xC0) == 0x80) n--;
        memcpy(out + *at, line, n);
        memcpy(out + *at + n, "...\n", 4);
        *at += n + 4;
        return 1;
    }
    memcpy(out + *at, line, n);
    out[*at + n] = '\n';
    *at += n + 1;
    return 1;
}

static void notes_build(uint8_t *out, int version, const AuraSchema *s, const AuraBlockInfo *blocks, int64_t nblocks,
                        int64_t rows, int64_t level_rows, const char *description, const char *book_note) {
    const size_t lim = AURA_NOTES_BYTES - 17; /* the lines; then spaces, a line break and the checksum line */
    size_t at = 0;
    char line[1200];
    memset(out, ' ', AURA_NOTES_BYTES);
    {
        const int v = version;
        const char *fver = v <= AURA_VERSION ? AURA_FORMAT_STR : v == AURA_VERSION_11 ? "1.1"
                         : v == AURA_VERSION_12 ? "1.2" : AURA_FORMAT_MAX_STR;
        snprintf(line, sizeof line, "file: Aura columnar market data, format %s (v%d)", fver, v);
    }
    notes_line(out, &at, lim, line, 0);
    notes_line(out, &at, lim, "about: https://github.com/curvefit/aura", 0);
    notes_line(out, &at, lim, "read: Python aura.read(path) (pip install aura-format), Rust crate aura, or shell: aura head FILE", 0);
    snprintf(line, sizeof line, "description: %s", description ? description : "");
    notes_line(out, &at, lim, line, 1);
    if (s->num_groups)
        snprintf(line, sizeof line, s->key_mode == AURA_KEY_NONE ? "rows: %lld, with %lld child rows"
                 : "rows: %lld messages, %lld level rows (an order book)", (long long)rows, (long long)level_rows);
    else snprintf(line, sizeof line, "rows: %lld", (long long)rows);
    notes_line(out, &at, lim, line, 0);
    snprintf(line, sizeof line, "columns: %u", s->num_columns + s->num_derived);
    notes_line(out, &at, lim, line, 0);
    if (s->ts_column >= 0 && (uint32_t)s->ts_column < s->num_columns) {
        const AuraColumn *ts = &s->columns[s->ts_column];
        /* the range from the block directory, for a time column whose stored values order as int64 (SPEC 1.3) */
        int int_order = ((ts->phys_kind == AURA_KIND_INT64 && !(ts->column_flags & AURA_COL_F32) &&
                          ts->logical.type != AURA_T_UINT64 && ts->logical.type != AURA_T_FLOAT16) ||
                         (ts->phys_kind == AURA_KIND_FLOAT64 && ts->scale <= 18));
        int got = 0;
        int64_t lo = 0, hi = 0;
        for (int64_t b = 0; int_order && b < nblocks; b++) {
            if (blocks[b].parent_rows <= 0 || blocks[b].min_ts > blocks[b].max_ts) continue;
            if (!got || blocks[b].min_ts < lo) lo = blocks[b].min_ts;
            if (!got || blocks[b].max_ts > hi) hi = blocks[b].max_ts;
            got = 1;
        }
        if (got) {
            char a[48], z[48];
            notes_time(a, sizeof a, ts, lo);
            notes_time(z, sizeof z, ts, hi);
            snprintf(line, sizeof line, "time: %s .. %s (column %.63s)", a, z, ts->name);
        } else {
            snprintf(line, sizeof line, "time: column %.63s", ts->name);
        }
        notes_line(out, &at, lim, line, 1);
    }
    if (book_note && book_note[0]) { /* what the rows say about the book (7.9), when it fits whole */
        snprintf(line, sizeof line, "book: %s", book_note);
        notes_line(out, &at, lim, line, 0);
    }
    {   /* the plan in short: how many columns each predictor codes; the full text follows the block */
        int cnt[AURA_OP_FOLLOW + 1] = {0}, n = 0;
        for (uint32_t i = 0; i < s->num_columns; i++) if (s->columns[i].pred_op <= AURA_OP_FOLLOW) cnt[s->columns[i].pred_op]++;
        n = snprintf(line, sizeof line, "plan:");
        for (int op = 0; op <= AURA_OP_FOLLOW && (size_t)n < sizeof line - 40; op++)
            if (cnt[op]) n += snprintf(line + n, sizeof line - (size_t)n, " %d %s,", cnt[op], aura_code_name(AURA_NAME_PRED, op));
        if (n > 0 && line[n - 1] == ',') n--;
        snprintf(line + n, sizeof line - (size_t)n, "%s", s->profile == AURA_PROFILE_SMALL ? " (aura plan export FILE prints it)"
                                                                                           : " (its text follows this block)");
        notes_line(out, &at, lim, line, 1);
    }
    out[AURA_NOTES_BYTES - 17] = '\n';
    char crc[17];
    snprintf(crc, sizeof crc, "crc32: %08x\n", aura_crc32(out, AURA_NOTES_BYTES - 16, 0));
    memcpy(out + AURA_NOTES_BYTES - 16, crc, 16);
}

int aura_file_notes(const AuraFile *f, const char **text, uint32_t *len) {
    if (!f || !text || !len) return AURA_ERR_ARGS;
    *text = (const char *)f->data + AURA_NOTES_OFFSET;
    *len = AURA_NOTES_BYTES;
    return notes_crc_ok(f->data + AURA_NOTES_OFFSET) ? AURA_OK : AURA_ERR_CRC;
}

int aura_file_note(const AuraFile *f, const char *key, const char **value, uint32_t *len) {
    if (!f || !key || !value || !len) return AURA_ERR_ARGS;
    const char *n = (const char *)f->data + AURA_NOTES_OFFSET, *end = n + AURA_NOTES_BYTES;
    size_t kl = strlen(key);
    for (const char *p = n; p < end;) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *le = nl ? nl : end;
        if ((size_t)(le - p) >= kl + 2 && !memcmp(p, key, kl) && p[kl] == ':' && p[kl + 1] == ' ') {
            *value = p + kl + 2;
            *len = (uint32_t)(le - *value);
            return AURA_OK;
        }
        if (!nl) break;
        p = nl + 1;
    }
    return AURA_ERR_NOT_FOUND;
}

int aura_file_plan_text(const AuraFile *f, const char **text, int64_t *len) {
    if (!f || !text || !len) return AURA_ERR_ARGS;
    *text = (const char *)f->plan_text;
    *len = f->plan_text_len;
    return AURA_OK;
}

int aura_notes_edit(const char *path, const char *description) {
    g_last_error[0] = 0;
    if (!path) return AURA_ERR_ARGS;
    if (description && !description[0]) description = NULL;
    const char *why = description_check(description);
    if (why) return terr(AURA_ERR_ARGS, "%s", why);
    AuraFile *f = NULL;
    int rc = aura_file_open_path(&f, path, 0);
    if (rc != AURA_OK) return rc;
    uint8_t notes[AURA_NOTES_BYTES];
    char book[192] = ""; /* the writer's book line is a fact of the rows: kept from the area when it holds */
    const char *bv;
    uint32_t bl;
    if (notes_crc_ok(f->data + AURA_NOTES_OFFSET) && aura_file_note(f, "book", &bv, &bl) == AURA_OK && bl < sizeof book)
        memcpy(book, bv, bl), book[bl] = 0;
    notes_build(notes, f->version, &f->schema, f->blocks, f->nblocks, f->tot_parent, f->tot_child, description, book);
    aura_file_close(f);
    if (aura_os_write_at(path, AURA_NOTES_OFFSET, notes, sizeof notes) != 0)
        return terr(AURA_ERR_IO, "cannot write the notes of '%s': %s", path, strerror(errno));
    return AURA_OK;
}

/* ---- What discovery found (aura_writer_suggest) ------------------------------------------------------------- */
int aura_writer_suggest(const AuraWriter *w, char **text) {
    g_last_error[0] = 0;
    if (!w || !text) return AURA_ERR_ARGS;
    *text = NULL;
    if (!w->finished) return terr(AURA_ERR_ARGS, "what the writer found is known once it is finished (aura_writer_finish)");
    const AuraSchema *s = &w->schema;
    BufW o = {0};
    plan_text_write(s, w->derived, &o);
    pt_puts(&o, "# The lines above are the plan: pass them as a saved plan to write other tables with these columns.\n");
    if (w->time_note[0]) { pt_puts(&o, "# time: "); pt_puts(&o, w->time_note); pt_puts(&o, "\n"); }
    if (w->book_note[0]) { pt_puts(&o, "# book: "); pt_puts(&o, w->book_note); pt_puts(&o, "\n"); }
    if (s->num_derived) {
        /* a book: who decided each role (7.9); a wide snapshot table's levels are found by its column names */
        pt_puts(&o, "# Roles of the order book (found: by the writer from the values, then the names; stated: by the caller):\n");
        for (uint32_t i = 0; i < s->num_columns; i++) {
            const uint8_t r = s->columns[i].role;
            if (!(r & AURA_ROLE_MASK) || (r & AURA_ROLE_HIDDEN) || (r & AURA_ROLE_MASK) >= AURA_ROLE_ALL) continue;
            pt_printf(&o, "# %s: ", PLAN_ROLES[r & AURA_ROLE_MASK]);
            pt_name(&o, s->columns[i].name);
            pt_printf(&o, " (%s)\n", (r & AURA_ROLE_FOUND) ? "found" : "stated");
        }
        uint32_t levels = 0;
        for (uint32_t k = 0; k < s->num_derived; k++) {
            const AuraDerived *d = &w->derived[k];
            if ((d->role & AURA_ROLE_MASK) != AURA_ROLE_SIDE) { levels++; continue; }
            pt_puts(&o, "# side: ");
            pt_name(&o, d->name);
            pt_printf(&o, " (%s)\n", (d->role & AURA_ROLE_FOUND) ? "found" : "stated");
        }
        if (levels) pt_printf(&o, "# levels: %u level columns of a wide snapshot table, by their names\n", levels);
        if (s->book_flags & AURA_BOOK_NO_TIME) pt_puts(&o, "# time: none (stated)\n");
        if (s->book_flags & AURA_BOOK_NO_SNAPSHOT) pt_puts(&o, "# snapshot: none (stated)\n");
    }
    int any = 0;
    pt_puts(&o, "# Columns as coded (bytes per row: the planner's pricing of its sample; a column that reads another or has "
                "a context also\n# says what that saves against the column coded from its own history; instructions per "
                "row: what the predictor\n# and the context add to a read, from the planner's decode-work table):\n");
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *c = &s->columns[i];
        int related = c->ref_a != AURA_NO_COLUMN || c->ref_b != AURA_NO_COLUMN || c->ctx_column != AURA_NO_COLUMN ||
                      c->ctx_mode != AURA_CTX_NONE;
        any |= related;
        pt_puts(&o, "# ");
        pt_name(&o, c->name);
        pt_printf(&o, ": %s", aura_code_name(AURA_NAME_PRED, c->pred_op));
        if (c->ref_a != AURA_NO_COLUMN || c->ref_b != AURA_NO_COLUMN) {
            bw_u8(&o, '(');
            if (c->ref_a != AURA_NO_COLUMN) pt_name(&o, s->columns[c->ref_a].name); else bw_u8(&o, '-');
            if (c->ref_b != AURA_NO_COLUMN) { bw_u8(&o, ','); pt_name(&o, s->columns[c->ref_b].name); }
            bw_u8(&o, ')');
        }
        if (c->ctx_mode != AURA_CTX_NONE) {
            pt_printf(&o, " ctx=%s", aura_code_name(AURA_NAME_CTX, c->ctx_mode));
            if (c->ctx_column != AURA_NO_COLUMN) { bw_u8(&o, '('); pt_name(&o, s->columns[c->ctx_column].name); bw_u8(&o, ')'); }
        }
        if (c->pred_op == AURA_OP_FOLLOW && c->pred_param) pt_printf(&o, " form=%s", PLAN_FOLLOW[c->pred_param & 3]);
        const PlanGain *g = w->gain ? &w->gain[i] : NULL;
        if (g && related && g->own_bytes >= 0 && g->rows > 0)
            pt_printf(&o, " saves %.3f bytes/row (%.3f alone, %.3f with it, %lld sample rows)",
                      (g->own_bytes - g->plan_bytes) / (double)g->rows, g->own_bytes / (double)g->rows,
                      g->plan_bytes / (double)g->rows, (long long)g->rows);
        else if (g && g->plan_bytes >= 0 && g->rows > 0)
            pt_printf(&o, " %.3f bytes/row (%lld sample rows)", g->plan_bytes / (double)g->rows, (long long)g->rows);
        else pt_puts(&o, " (stated, a book's own coding, or taken from a saved plan: not priced)");
        pt_printf(&o, ", decode %+.1f instructions/row\n", aura_plan_decode_ins(c->pred_op, c->pred_param, c->ctx_mode));
    }
    if (!any) pt_puts(&o, "# No relation between columns was found: every column is coded from its own history.\n");
    bw_u8(&o, 0);
    if (o.err) { free(o.data); return terr(AURA_ERR_NOMEM, "out of memory"); }
    *text = (char *)o.data;
    return AURA_OK;
}
