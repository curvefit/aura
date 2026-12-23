/* schema.c: schema building (aura_schema_init, aura_schema_add_column), schema validation and the column
   dependency masks.
   May call: util.
   docs/SPEC.md: 3.3, 3.4. Included by the unity file csrc/aura.c. */

void aura_schema_init(AuraSchema *s) {
    memset(s, 0, sizeof(*s));
    s->block_target = AURA_DEFAULT_BLOCK;
    s->ts_column      = -1;
    s->profile      = AURA_PROFILE_DEFAULT;
}

int aura_schema_add_column(AuraSchema *s, const char *name, uint8_t phys_kind, uint8_t axis,
                         uint8_t scale, uint8_t column_flags, uint8_t pred_op,
                         uint16_t ref_a, uint16_t ref_b, uint8_t ctx_mode, uint16_t ctx_column) {
    if (!s || !name || s->num_columns >= AURA_MAX_COLUMNS) return AURA_ERR_SCHEMA;
    size_t nlen = strlen(name);
    if (nlen == 0 || nlen >= AURA_MAX_NAME) return AURA_ERR_SCHEMA;
    int idx = (int)s->num_columns++;
    AuraColumn *sl = &s->columns[idx];
    memset(sl, 0, sizeof(*sl));
    memcpy(sl->name, name, nlen + 1);
    sl->phys_kind  = phys_kind;
    sl->axis       = axis;
    sl->scale      = scale;
    sl->column_flags = column_flags;
    sl->pred_op    = pred_op;
    sl->ref_a      = ref_a;
    sl->ref_b      = ref_b;
    sl->ctx_mode   = ctx_mode;
    sl->ctx_column   = ctx_column;
    sl->cond_column  = AURA_NO_COLUMN;
    sl->position     = (uint32_t)idx;
    static const uint8_t plain_type[5] = {AURA_T_INT64, AURA_T_FLOAT64, AURA_T_BOOL, AURA_T_FIXED_BINARY, AURA_T_STRING};
    sl->logical.type = phys_kind <= AURA_KIND_STR ? plain_type[phys_kind] : AURA_T_INT64;
    if (phys_kind == AURA_KIND_BYTES16) sl->logical.fixed_width = 16;
    if (phys_kind == AURA_KIND_INT64 && scale > 0 && scale <= 18) { /* int64 ticks at a scale: a decimal */
        sl->logical.type = AURA_T_DECIMAL;
        sl->logical.dec_width = 8;
        sl->logical.dec_precision = 18;
        sl->logical.dec_scale = scale;
    }
    return idx;
}

/* Text stored as numbers (docs/SPEC.md 1.6): the value text s has in a column of form c (1 with *value or b16
   set), or 0 when it would not format back to exactly s (aura_file_text). The typed writer's test of every
   value, and the row filter's conversion. */
static int text_parse(const AuraColumn *c, const uint8_t *s, int64_t len, int64_t *value, uint8_t *b16) {
    if (c->text_form == AURA_TEXT_INT) {
        if (len < 1 || len > 20) return 0;
        int neg = s[0] == '-';
        int64_t k = neg;
        if (k == len || (s[k] == '0' && len - k > 1) || (neg && len == 2 && s[1] == '0')) return 0;
        uint64_t u = 0;
        for (; k < len; k++) {
            unsigned d = (unsigned)s[k] - '0';
            if (d > 9 || u > (UINT64_MAX - d) / 10) return 0;
            u = u * 10 + d;
        }
        if (neg ? u > (uint64_t)INT64_MAX + 1 : u > (uint64_t)INT64_MAX) return 0;
        *value = neg ? (int64_t)(0ULL - u) : (int64_t)u;
        return 1;
    }
    if (c->text_form == AURA_TEXT_TEMPLATE) {
        if (len != c->text_arg) return 0;
        int64_t x = 0;
        uint8_t d = 0;
        for (int64_t k = 0; k < len; k++) {
            if (d < c->text_ndig && c->text_pos[d] == k) {
                unsigned v = (unsigned)s[k] - '0';
                if (v > 9) return 0;
                x = x * 10 + v;
                d++;
            } else if (s[k] != c->text_lit[k]) {
                return 0;
            }
        }
        *value = x;
        return 1;
    }
    if (c->text_form == AURA_TEXT_UUID) {
        int dashed = c->text_arg <= AURA_UUID_UPPER, upper = c->text_arg & 1;
        if (len != (dashed ? 36 : 32)) return 0;
        int64_t k = 0;
        for (int b = 0; b < 16; b++) {
            if (dashed && (b == 4 || b == 6 || b == 8 || b == 10)) { if (s[k++] != '-') return 0; }
            uint8_t nib[2];
            for (int h = 0; h < 2; h++) {
                uint8_t ch = s[k++];
                if (ch >= '0' && ch <= '9') nib[h] = (uint8_t)(ch - '0');
                else if (upper && ch >= 'A' && ch <= 'F') nib[h] = (uint8_t)(ch - 'A' + 10);
                else if (!upper && ch >= 'a' && ch <= 'f') nib[h] = (uint8_t)(ch - 'a' + 10);
                else return 0;
            }
            b16[b] = (uint8_t)(nib[0] << 4 | nib[1]);
        }
        return 1;
    }
    return 0;
}

/* The logical type of a column against how it is stored (docs/SPEC.md 3.4): type parameters in range, the
   physical kind and scale the type allows, the holding hint, and the positions a permutation. */
static int logical_index_type(uint8_t t) { return t >= AURA_T_INT8 && t <= AURA_T_UINT64; }

/* A logical type's own fields: parameters in range and only the type's own set, the holding hint */
static int logical_params_ok(const AuraLogical *lg) {
    uint8_t t = lg->type;
    if (t >= AURA_T_COUNT || lg->hold > AURA_HOLD_DICT) return 0;
    if (lg->not_null > 1 || (lg->not_null && t == AURA_T_NULL)) return 0; /* a column of nulls is not "not null" */
    if (lg->hold == AURA_HOLD_DICT ? (!logical_index_type(lg->dict_index) || lg->dict_ordered > 1)
                                   : (lg->dict_index || lg->dict_ordered))
        return 0;
    if ((lg->hold == AURA_HOLD_LARGE || lg->hold == AURA_HOLD_VIEW) && t != AURA_T_STRING && t != AURA_T_BINARY)
        return 0;
    /* parameters: only the type's own may be set */
    int has_unit = t == AURA_T_TIMESTAMP || t == AURA_T_TIME32 || t == AURA_T_TIME64 || t == AURA_T_DURATION;
    if (!has_unit && lg->unit) return 0;
    if (t == AURA_T_TIMESTAMP || t == AURA_T_DURATION) { if (lg->unit > AURA_UNIT_NS) return 0; }
    if (t == AURA_T_TIME32 && lg->unit > AURA_UNIT_MS) return 0;
    if (t == AURA_T_TIME64 && lg->unit != AURA_UNIT_US && lg->unit != AURA_UNIT_NS) return 0;
    if (memchr(lg->tz, 0, sizeof(lg->tz)) == NULL || (t != AURA_T_TIMESTAMP && lg->tz[0])) return 0;
    if (t == AURA_T_DECIMAL) {
        if ((lg->dec_width != 4 && lg->dec_width != 8 && lg->dec_width != 16 && lg->dec_width != 32) ||
            lg->dec_precision < 1 || lg->dec_precision > 76 || lg->dec_scale > 76)
            return 0;
    } else if (lg->dec_width || lg->dec_precision || lg->dec_scale) {
        return 0;
    }
    if (t == AURA_T_FIXED_BINARY ? (lg->fixed_width < 1 || lg->fixed_width > (1u << 24)) : lg->fixed_width != 0)
        return 0;
    return 1;
}

/* Why the last validate_schema on this thread failed: the column and the rule (plan text errors name them) */
static _Thread_local char g_schema_why[320];
static int vs_fail(const AuraSchema *s, int i, const char *rule) {
    if (i >= 0 && s && (uint32_t)i < s->num_columns)
        snprintf(g_schema_why, sizeof g_schema_why, "column '%.63s': %s", s->columns[i].name, rule);
    else snprintf(g_schema_why, sizeof g_schema_why, "%s", rule);
    return AURA_ERR_SCHEMA;
}

static int validate_logical(const AuraSchema *s) {
    uint64_t seen[2 * AURA_MASK_WORDS] = {0}; /* positions of the stored and the derived columns */
    const uint32_t npos = s->num_columns + s->num_derived;
    if (s->num_derived > AURA_MAX_COLUMNS) return !vs_fail(s, -1, "more derived columns than the format holds");
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        const AuraLogical *lg = &sl->logical;
        uint8_t t = lg->type, k = sl->phys_kind, sc = sl->scale, fl = sl->column_flags;
        if (sl->position >= npos || ((seen[sl->position >> 6] >> (sl->position & 63)) & 1)) return !vs_fail(s, (int)(i), "its pos= is out of range or used twice");
        seen[sl->position >> 6] |= 1ULL << (sl->position & 63);
        if (!logical_params_ok(lg) || (t == AURA_T_DECIMAL && lg->dec_scale < sc)) return !vs_fail(s, (int)(i), "its type's parameters are not valid (a decimal's scale is at most its type's scale)");
        if (col_has_places(sl) && !(fl & AURA_COL_EXCEPTIONS))
            return !vs_fail(s, (int)(i), "a decimal at another scale than its type's needs the flag exceptions (a place for the values with more places)");
        if (lg->not_null && (fl & AURA_COL_NULLABLE)) return !vs_fail(s, (int)(i), "a column declared not null is not nullable");
        /* the stored kind the type allows */
        int ok;
        switch (t) {
        case AURA_T_NULL: ok = k == AURA_KIND_BOOL && (fl & AURA_COL_NULLABLE); break;
        case AURA_T_BOOL: ok = k == AURA_KIND_BOOL; break;
        case AURA_T_FLOAT32: /* a decimal, or the 32-bit pattern */
            ok = (k == AURA_KIND_FLOAT64 && sc <= 18) || (k == AURA_KIND_INT64 && sc == 0 && (fl & AURA_COL_F32));
            break;
        case AURA_T_FLOAT64: ok = k == AURA_KIND_FLOAT64; break;
        case AURA_T_DECIMAL: ok = k == AURA_KIND_INT64; break;
        case AURA_T_STRING: case AURA_T_BINARY: ok = k == AURA_KIND_STR; break;
        case AURA_T_FIXED_BINARY: ok = lg->fixed_width == 16 ? k == AURA_KIND_BYTES16 : k == AURA_KIND_STR; break;
        case AURA_T_UUID: ok = k == AURA_KIND_BYTES16; break;
        default: /* integers, float16 bits, dates, times, durations: an int64 lane at scale 0 */
            ok = k == AURA_KIND_INT64 && sc == 0;
        }
        if (sl->text_form) {
            /* text stored as numbers (1.6): a text type, INT64 at scale 0 (int, template) or BYTES16 (UUID),
               always with exceptions for the values that are not of the form */
            int text = t == AURA_T_STRING || t == AURA_T_BINARY || (t == AURA_T_FIXED_BINARY && lg->fixed_width != 16);
            if (!text || sl->text_form > AURA_TEXT_UUID || !(fl & AURA_COL_EXCEPTIONS) || sl->axis != 0 ||
                (fl & ~(AURA_COL_EXCEPTIONS | AURA_COL_NULLABLE)) || sc != 0)
                return !vs_fail(s, (int)(i), "a text form needs a text type, exceptions, the parent axis and scale 0");
            if (sl->text_form == AURA_TEXT_UUID ? (k != AURA_KIND_BYTES16 || sl->text_arg > AURA_UUID_HEX_UPPER)
                                                : k != AURA_KIND_INT64)
                return !vs_fail(s, (int)(i), "a text form's kind: int64 for int and template, bytes16 for uuid");
            if (sl->text_form == AURA_TEXT_TEMPLATE) {
                uint8_t w = sl->text_arg, nd = sl->text_ndig;
                if (w < 1 || w > 64 || nd < 1 || nd > 18) return !vs_fail(s, (int)(i), "a template has 1 .. 64 bytes and 1 .. 18 digit positions");
                for (uint8_t d = 0; d < nd; d++)
                    if (sl->text_pos[d] >= w || (d && sl->text_pos[d] <= sl->text_pos[d - 1]) ||
                        sl->text_lit[sl->text_pos[d]] != '0')
                        return !vs_fail(s, (int)(i), "a template's digit positions rise inside the layout, each on a '0'");
            } else if (sl->text_ndig || (sl->text_form == AURA_TEXT_INT && sl->text_arg)) {
                return !vs_fail(s, (int)(i), "only a template has digit positions");
            }
            if (t == AURA_T_FIXED_BINARY && sl->text_form == AURA_TEXT_TEMPLATE && lg->fixed_width != sl->text_arg)
                return !vs_fail(s, (int)(i), "a fixed-width template is as wide as the type");
        } else if (!ok || sl->text_arg || sl->text_ndig) {
            return !vs_fail(s, (int)(i), "its kind or scale is not one its type allows (float64: kind=float64; float32: a decimal scale or the bits as int64 with f32; integers, dates, times: int64 at scale 0; text: str)");
        }
        if ((fl & AURA_COL_F32) && t != AURA_T_FLOAT32) return !vs_fail(s, (int)(i), "the flag f32 is for float32 columns");
    }
    return 1;
}

static int validate_schema(const AuraSchema *s) {
    g_schema_why[0] = 0;
    if (!s || s->num_columns == 0 || s->num_columns > AURA_MAX_COLUMNS) return vs_fail(s, -1, "a plan has 1 to the format's maximum columns");
    if (s->num_groups > AURA_MAX_GROUPS) return vs_fail(s, -1, "too many groups");
    int has_child = 0;
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        if (sl->phys_kind > AURA_KIND_STR) return vs_fail(s, (int)(i), "unknown kind");
        if (sl->axis > 1) return vs_fail(s, (int)(i), "axis is 0 or 1");
        if (sl->axis == 1) has_child = 1;
        if (sl->scale > 18 && sl->scale != 255) return vs_fail(s, (int)(i), "scale is 0 .. 18 or raw");
        if (sl->pred_op > AURA_OP_FOLLOW && sl->pred_op != AURA_OP_AUTO) return vs_fail(s, (int)(i), "unknown predictor");
        if (sl->ref_a != AURA_NO_COLUMN && sl->ref_a >= i) return vs_fail(s, (int)(i), "a predictor refers only to columns on earlier lines (a plan's line order is its storage order)");
        if (sl->ref_b != AURA_NO_COLUMN && sl->ref_b >= i) return vs_fail(s, (int)(i), "a predictor refers only to columns on earlier lines (a plan's line order is its storage order)");
        if (sl->ctx_column != AURA_NO_COLUMN && sl->ctx_column >= i) return vs_fail(s, (int)(i), "a context reads only a column on an earlier line (a plan's line order is its storage order)");
        if (sl->cond_column != AURA_NO_COLUMN && sl->cond_column >= i) return vs_fail(s, (int)(i), "cond= names only a column on an earlier line");
        if ((sl->column_flags & AURA_COL_NULLABLE) && (sl->pred_op == AURA_OP_LADDER || sl->pred_op == AURA_OP_STATE))
            return vs_fail(s, (int)(i), "a ladder or state column cannot be nullable");
        if (sl->column_flags & ~(AURA_COL_UNSIGNED | AURA_COL_NULLABLE | AURA_COL_OMIT_WHEN_ZERO | AURA_COL_SHIFT_M1 |
                               AURA_COL_SNAP_CLEAR | AURA_COL_EXCEPTIONS | AURA_COL_F32 | AURA_COL_KEY_STATS))
            return vs_fail(s, (int)(i), "unknown flag");
        if ((sl->column_flags & AURA_COL_F32) && sl->phys_kind != AURA_KIND_INT64) return vs_fail(s, (int)(i), "the flag f32 is for kind=int64");
        if (sl->pred_op == AURA_OP_FLOAT_EXPR &&  /* a raw double, or float32 bits */
            !((sl->phys_kind == AURA_KIND_FLOAT64 && sl->scale == 255) ||
              (sl->phys_kind == AURA_KIND_INT64 && (sl->column_flags & AURA_COL_F32))))
            return vs_fail(s, (int)(i), "float_expr reads a raw double (kind=float64 scale=raw) or float32 bits");
        /* Exceptions patch the values of a decimal float or an integer column; a book, omit or time column
           reads ticks */
        if ((sl->column_flags & AURA_COL_EXCEPTIONS) &&
            (!(sl->phys_kind == AURA_KIND_INT64 || (sl->phys_kind == AURA_KIND_FLOAT64 && sl->scale <= 18) ||
               (sl->phys_kind == AURA_KIND_BYTES16 && sl->text_form == AURA_TEXT_UUID)) ||
             (sl->column_flags & AURA_COL_OMIT_WHEN_ZERO) ||
             sl->pred_op == AURA_OP_LADDER || sl->pred_op == AURA_OP_STATE || s->ts_column == (int32_t)i))
            return vs_fail(s, (int)(i), "exceptions are for an int64 column or a float64 at a decimal scale, never for a book, omit or time column");
        if (sl->ctx_mode > AURA_CTX_PRICE_PATH5 && sl->ctx_mode != AURA_CTX_AUTO) return vs_fail(s, (int)(i), "unknown context");
    }
    if (has_child && s->num_groups == 0) return vs_fail(s, -1, "a column on axis 1 needs the groups of a book");
    if (s->key_mode > AURA_KEY_GROUP_PRICE || s->profile > AURA_PROFILE_SMALL) return vs_fail(s, -1, "unknown book key or profile");
    if (s->block_target == 0 || s->block_target > (1u << 24)) return vs_fail(s, -1, "block_rows is 1 .. 16777216");
    if (!validate_logical(s)) return AURA_ERR_SCHEMA;
    /* Format 1.2 key_stats columns (docs/SPEC.md 3.4, 3.7): at most AURA_MAX_KEY_COLS parent-axis integer/time or
       dictionary-text columns, without omit_when_zero, f32, exceptions, or text_form. */
    uint32_t nkey = 0;
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        if (!(sl->column_flags & AURA_COL_KEY_STATS)) continue;
        if (++nkey > AURA_MAX_KEY_COLS)
            return vs_fail(s, (int)(i), "at most 8 key_stats columns per file");
        if (sl->axis != 0)
            return vs_fail(s, (int)(i), "key_stats is allowed on axis 0 (parent) columns only");
        if (sl->column_flags & (AURA_COL_OMIT_WHEN_ZERO | AURA_COL_F32 | AURA_COL_EXCEPTIONS))
            return vs_fail(s, (int)(i), "key_stats cannot be combined with omit_when_zero, f32 or exceptions");
        if (sl->text_form != 0)
            return vs_fail(s, (int)(i), "key_stats requires dictionary storage for text columns (not a text form)");
        const uint8_t ty = sl->logical.type;
        const int int_ok = sl->phys_kind == AURA_KIND_INT64 && sl->scale == 0 &&
                           (logical_index_type(ty) || ty == AURA_T_TIMESTAMP || ty == AURA_T_DATE32 ||
                            ty == AURA_T_DATE64 || ty == AURA_T_TIME32 || ty == AURA_T_TIME64 ||
                            ty == AURA_T_DURATION);
        const int str_ok = sl->phys_kind == AURA_KIND_STR;
        if (!int_ok && !str_ok)
            return vs_fail(s, (int)(i), "key_stats is for integer, date/time or dictionary text/binary columns");
    }

    /* Everything a predictor, context or condition reads must exist, lie on the same axis and hold integers:
       the encoder and decoder index these columns row by row without further checks. */
    int snap = -1, first_child = -1;
    for (uint32_t i = 0; i < s->num_columns; i++) {
        if (s->columns[i].axis == 1 && first_child < 0) first_child = (int)i;
        if (s->columns[i].column_flags & AURA_COL_SNAP_CLEAR) {
            if (snap >= 0) return vs_fail(s, (int)(i), "only one snap_clear column");
            snap = (int)i;
        }
    }
    if (snap >= 0) {
        /* The snapshot flag is read while the child columns are coded, so it is a parent column before them */
        const AuraColumn *sn = &s->columns[snap];
        if (sn->axis != 0 || (sn->phys_kind != AURA_KIND_BOOL && sn->phys_kind != AURA_KIND_INT64)) return vs_fail(s, (int)(snap), "the snap_clear column is a bool or int64 column on axis 0");
        if (first_child >= 0 && snap > first_child) return vs_fail(s, (int)(snap), "the snap_clear column comes before the level columns");
    }
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        uint8_t op = sl->pred_op, cm = sl->ctx_mode;
#define AURA_REF_OK(r) ((r) != AURA_NO_COLUMN && s->columns[(r)].axis == sl->axis && s->columns[(r)].phys_kind != AURA_KIND_BYTES16)
        int need_a = (op == AURA_OP_SIGNED_STEP || op == AURA_OP_DIFF || op == AURA_OP_DIFF_PREV ||
                      op == AURA_OP_CLAMP_HI || op == AURA_OP_CLAMP_LO || op == AURA_OP_PRODUCT || op == AURA_OP_STATE ||
                      op == AURA_OP_KEY_STEP || op == AURA_OP_KEY_STATE || op == AURA_OP_DELTA_DIFF ||
                      op == AURA_OP_FLOAT_EXPR);
        int need_b = (op == AURA_OP_CLAMP_HI || op == AURA_OP_CLAMP_LO || op == AURA_OP_PRODUCT);
        if (need_a && !AURA_REF_OK(sl->ref_a)) return vs_fail(s, (int)(i), "its predictor needs a reference: a column on the same axis, not a 16-byte id");
        if (need_b && !AURA_REF_OK(sl->ref_b)) return vs_fail(s, (int)(i), "its predictor needs a second reference: a column on the same axis, not a 16-byte id");
        if (op == AURA_OP_FLOAT_EXPR && sl->ref_b != AURA_NO_COLUMN && !AURA_REF_OK(sl->ref_b)) return vs_fail(s, (int)(i), "float_expr's second reference: a column on the same axis, not a 16-byte id");
        if (op == AURA_OP_FOLLOW && ((sl->ref_a != AURA_NO_COLUMN && !AURA_REF_OK(sl->ref_a)) || sl->ref_b != AURA_NO_COLUMN))
            return vs_fail(s, (int)(i), "follow reads one column on the same axis (or none)");
        if ((op == AURA_OP_LADDER || op == AURA_OP_STATE) && (sl->axis != 1 || s->num_groups == 0)) return vs_fail(s, (int)(i), "ladder and state are for the level columns (axis 1) of a book");
        if (sl->phys_kind == AURA_KIND_BYTES16 && op != AURA_OP_RAW && op != AURA_OP_AUTO) return vs_fail(s, (int)(i), "a 16-byte id is stored raw");
        if (op == AURA_OP_FLIP && sl->phys_kind != AURA_KIND_BOOL) return vs_fail(s, (int)(i), "the predictor flip is for kind=bool columns"); /* FLIP keeps one bit */
        if (cm != AURA_CTX_NONE && cm != AURA_CTX_AUTO && cm != AURA_CTX_DEPTH8 && sl->ctx_column != AURA_NO_COLUMN &&
            !AURA_REF_OK(sl->ctx_column))
            return vs_fail(s, (int)(i), "its context column must be on the same axis and not a 16-byte id");
        if (cm == AURA_CTX_DT_FLIP4 && sl->ref_a != AURA_NO_COLUMN && !AURA_REF_OK(sl->ref_a)) return vs_fail(s, (int)(i), "dt_flip4 reads the predictor's reference: a column on the same axis");
        if (sl->column_flags & AURA_COL_OMIT_WHEN_ZERO) {
            if (!AURA_REF_OK(sl->cond_column)) return vs_fail(s, (int)(i), "omit_when_zero needs cond= on the same axis");
            if (op != AURA_OP_RAW && op != AURA_OP_DIFF && op != AURA_OP_AUTO) return vs_fail(s, (int)(i), "omit_when_zero takes the predictor raw or diff");
            if (sl->phys_kind == AURA_KIND_BYTES16) return vs_fail(s, (int)(i), "omit_when_zero is not for 16-byte ids");
        }
#undef AURA_REF_OK
    }
    /* Book columns: one LADDER column, at most MAX_STATE_COLS STATE columns, and nothing between the first and the
       last of them. The book is replayed once, at the last of these columns, so a column in between could not
       read the prices or quantities it would be predicted from. */
    {
        int first_book = -1, last_book = -1, n_ladder = 0, n_state = 0;
        for (uint32_t i = 0; i < s->num_columns; i++) {
            uint8_t op = s->columns[i].pred_op;
            if (op != AURA_OP_LADDER && op != AURA_OP_STATE) continue;
            if (op == AURA_OP_LADDER) n_ladder++; else n_state++;
            if (first_book < 0) first_book = (int)i;
            last_book = (int)i;
        }
        if (n_ladder > 1 || n_state > MAX_STATE_COLS) return vs_fail(s, -1, "a book has one ladder column and at most the format's state columns");
        for (int i = first_book; i >= 0 && i <= last_book; i++) {
            uint8_t op = s->columns[i].pred_op;
            if (op != AURA_OP_LADDER && op != AURA_OP_STATE) return vs_fail(s, (int)(i), "nothing but ladder and state columns between the book's first and last of them");
        }
        /* A book is an L2 price-level book (the book type is the header's key_mode): the LADDER column holds the
           prices, and every STATE column a value per price level, so it refers to the LADDER column */
        int lad = -1;
        for (uint32_t i = 0; i < s->num_columns; i++)
            if (s->columns[i].pred_op == AURA_OP_LADDER) lad = (int)i;
        if (lad >= 0 && s->key_mode != AURA_KEY_GROUP_PRICE) return vs_fail(s, -1, "a ladder column needs book=price");
        for (uint32_t i = 0; i < s->num_columns; i++)
            if (s->columns[i].pred_op == AURA_OP_STATE && (lad < 0 || s->columns[i].ref_a != (uint8_t)lad))
                return vs_fail(s, (int)(i), "a state column refers to the ladder column");
    }
    /* Book roles (7.9): only in a two-sided book; each on the column it describes */
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        uint8_t r = sl->role & AURA_ROLE_MASK;
        if (!sl->role) continue;
        if (s->key_mode != AURA_KEY_GROUP_PRICE || s->num_groups != 2) return vs_fail(s, (int)(i), "a role is only in a two-sided book with book=price");
        switch (r) {
        case AURA_ROLE_PRICE: if (sl->pred_op != AURA_OP_LADDER) return vs_fail(s, (int)(i), "the price role is on the ladder column"); break;
        case AURA_ROLE_QTY: if (sl->pred_op != AURA_OP_STATE) return vs_fail(s, (int)(i), "the quantity role is on a state column"); break;
        case AURA_ROLE_SNAPSHOT: case AURA_ROLE_MESSAGE: if (sl->axis != 0) return vs_fail(s, (int)(i), "the snapshot and message roles are on axis 0"); break;
        case AURA_ROLE_LEVEL: if (sl->axis != 1) return vs_fail(s, (int)(i), "the level role is on axis 1"); break;
        case AURA_ROLE_CLEAR: if (!(sl->column_flags & AURA_COL_SNAP_CLEAR)) return vs_fail(s, (int)(i), "the clear role is on the snap_clear column"); break;
        case AURA_ROLE_TIME: if (s->ts_column != (int32_t)i) return vs_fail(s, (int)(i), "the time role is on the time column"); break;
        case AURA_ROLE_GAP: case AURA_ROLE_UNKNOWN: /* Format 1.1 (7.10): BOOL message columns */
            if (sl->axis != 0 || sl->phys_kind != AURA_KIND_BOOL) return vs_fail(s, (int)(i), "the gap and unknown roles are on boolean columns of axis 0");
            if ((r == AURA_ROLE_UNKNOWN) != ((sl->role & AURA_ROLE_HIDDEN) != 0)) return vs_fail(s, (int)(i), "the unknown role is hidden, the gap role is not");
            break;
        default: return vs_fail(s, (int)(i), "this role is never stored"); /* SIDE and LEVEL_VALUE are derived columns, never stored */
        }
        if ((sl->role & AURA_ROLE_HIDDEN) && r != AURA_ROLE_CLEAR && r != AURA_ROLE_PRICE && r != AURA_ROLE_QTY &&
            r != AURA_ROLE_UNKNOWN)
            return vs_fail(s, (int)(i), "only the clear, unknown, price and quantity roles may be hidden");
    }
    {   /* a gap (7.10): one gap column, the unknown column with it, and the clear column the gaps clear the book with */
        int gap = 0, unk = 0, clr = 0;
        for (uint32_t i = 0; i < s->num_columns; i++) {
            const uint8_t r = s->columns[i].role & AURA_ROLE_MASK;
            gap += r == AURA_ROLE_GAP;
            unk += r == AURA_ROLE_UNKNOWN;
            clr += (s->columns[i].column_flags & AURA_COL_SNAP_CLEAR) != 0;
        }
        if (gap > 1 || gap != unk || (gap && !clr)) return vs_fail(s, -1, "a book with gaps has one gap column, one unknown column and a clear column");
    }
    if (s->ts_column >= 0) {
        if ((uint32_t)s->ts_column >= s->num_columns) return vs_fail(s, -1, "the time column is not a column");
        const AuraColumn *ts = &s->columns[s->ts_column];
        if (ts->axis != 0 || (ts->phys_kind != AURA_KIND_INT64 && ts->phys_kind != AURA_KIND_FLOAT64))
            return vs_fail(s, (int)(s->ts_column), "the time column is on axis 0 with kind int64 or float64");
        /* the time column orders blocks by its values: numbers and times, not decimals or times of day */
        uint8_t t = ts->logical.type;
        if (!(logical_index_type(t) || t == AURA_T_FLOAT16 || t == AURA_T_FLOAT32 || t == AURA_T_FLOAT64 ||
              t == AURA_T_TIMESTAMP || t == AURA_T_DATE32 || t == AURA_T_DATE64))
            return vs_fail(s, (int)(s->ts_column), "the time column is a number, a date or a timestamp (not a decimal or a time of day)");
    }
    return AURA_OK;
}

/* The derived columns of a book (docs/SPEC.md 7.9) against its schema (already valid): positions completing the
   permutation, names unique, a side of a supported type with two different values, or level columns of a wide
   snapshot table that describe, per side, the levels 0 .. L-1 of both the price and the quantity column once */
static int validate_derived(const AuraSchema *s, const AuraDerived *d, uint32_t nd) {
    if (nd != s->num_derived) return AURA_ERR_SCHEMA;
    if (s->book_flags & ~(AURA_BOOK_NO_SNAPSHOT | AURA_BOOK_NO_TIME | AURA_BOOK_EMPTY_ROWS)) return AURA_ERR_SCHEMA;
    if (!nd) return s->book_flags ? AURA_ERR_SCHEMA : AURA_OK;
    if (!d || s->key_mode != AURA_KEY_GROUP_PRICE || s->num_groups != 2) return AURA_ERR_SCHEMA;
    /* messages without levels as rows of the table: a book of level updates (a side), not a wide table */
    if ((s->book_flags & AURA_BOOK_EMPTY_ROWS) && (d[0].role & AURA_ROLE_MASK) != AURA_ROLE_SIDE) return AURA_ERR_SCHEMA;
    const uint32_t npos = s->num_columns + nd;
    uint8_t *seen = (uint8_t *)calloc(npos, 1);
    if (!seen) return AURA_ERR_NOMEM;
    for (uint32_t i = 0; i < s->num_columns; i++) seen[s->columns[i].position] = 1;
    int rc = AURA_OK, sides = 0, levels = 0;
    int64_t nlev[2][2] = {{0, 0}, {0, 0}}; /* [group][price 0 / qty 1]: entries */
    int64_t maxlev[2][2] = {{-1, -1}, {-1, -1}};
    int px = -1, qt = -1;
    for (uint32_t i = 0; i < s->num_columns; i++) {
        if ((s->columns[i].role & AURA_ROLE_MASK) == AURA_ROLE_PRICE) px = (int)i;
        if ((s->columns[i].role & AURA_ROLE_MASK) == AURA_ROLE_QTY) qt = (int)i;
    }
    for (uint32_t k = 0; k < nd && rc == AURA_OK; k++) {
        const AuraDerived *e = &d[k];
        size_t nl = strnlen(e->name, AURA_MAX_NAME);
        if (nl == 0 || nl >= AURA_MAX_NAME || e->position >= npos || seen[e->position] || !logical_params_ok(&e->logical))
            { rc = AURA_ERR_SCHEMA; break; }
        seen[e->position] = 1;
        for (uint32_t i = 0; i < s->num_columns && rc == AURA_OK; i++)
            if (!strcmp(s->columns[i].name, e->name)) rc = AURA_ERR_SCHEMA;
        for (uint32_t j = 0; j < k && rc == AURA_OK; j++)
            if (!strcmp(d[j].name, e->name)) rc = AURA_ERR_SCHEMA;
        if (rc != AURA_OK) break;
        const uint8_t t = e->logical.type;
        const uint8_t role = e->role & (uint8_t)~AURA_ROLE_FOUND;
        if (role == AURA_ROLE_SIDE) {
            sides++;
            int ok = e->logical.dec_width == 0;
            if (t == AURA_T_BOOL) {
                ok = ok && e->value_len[0] == 1 && e->value_len[1] == 1 && e->value[0][0] <= 1 && e->value[1][0] <= 1;
            } else if (t >= AURA_T_INT8 && t <= AURA_T_UINT64) {
                static const uint8_t bits[] = {8, 16, 32, 64, 8, 16, 32, 64};
                const int b = bits[t - AURA_T_INT8], sgn = t <= AURA_T_INT64;
                ok = ok && e->value_len[0] == 8 && e->value_len[1] == 8;
                for (int v = 0; ok && v < 2; v++) {
                    uint64_t u = 0;
                    for (int q = 0; q < 8; q++) u |= (uint64_t)e->value[v][q] << (8 * q);
                    if (b < 64) {
                        int64_t x = (int64_t)u;
                        ok = sgn ? (x >= -(INT64_C(1) << (b - 1)) && x < (INT64_C(1) << (b - 1))) : u < (UINT64_C(1) << b);
                    }
                }
            } else if (t == AURA_T_STRING || t == AURA_T_BINARY || t == AURA_T_NULL) {
                /* NULL: the side of a book without rows, whose column had no type of its own */
                ok = ok && e->value_len[0] < AURA_MAX_NAME && e->value_len[1] < AURA_MAX_NAME;
            } else {
                ok = 0;
            }
            if (ok) ok = e->value_len[0] != e->value_len[1] || memcmp(e->value[0], e->value[1], e->value_len[0]) != 0;
            if (!ok || e->group || e->missing || e->level || e->column) rc = AURA_ERR_SCHEMA;
        } else if (role == AURA_ROLE_LEVEL_VALUE) {
            levels++;
            int which = (int)e->column == px ? 0 : (int)e->column == qt ? 1 : -1;
            if (which < 0 || e->group > 1 || e->missing > AURA_MISSING_NONE || e->level >= AURA_MAX_MSG_LEVELS ||
                (t != AURA_T_INT64 && t != AURA_T_FLOAT64) || e->logical.hold || e->value_len[0] || e->value_len[1])
                { rc = AURA_ERR_SCHEMA; break; }
            nlev[e->group][which]++;
            if ((int64_t)e->level > maxlev[e->group][which]) maxlev[e->group][which] = e->level;
        } else {
            rc = AURA_ERR_SCHEMA;
        }
    }
    if (rc == AURA_OK && (sides > 1 || (sides && levels))) rc = AURA_ERR_SCHEMA;
    if (rc == AURA_OK && levels) {
        /* per side, levels 0 .. L-1 of the price and of the quantity, each once (the count and the largest level
           agree only then, as no two entries name one level twice: checked by the names' (group, level) below) */
        for (int g = 0; g < 2; g++)
            if (nlev[g][0] != maxlev[g][0] + 1 || nlev[g][1] != maxlev[g][1] + 1 || nlev[g][0] != nlev[g][1] ||
                nlev[g][0] == 0)
                rc = AURA_ERR_SCHEMA;
        for (uint32_t k = 0; k < nd && rc == AURA_OK; k++)
            for (uint32_t j = 0; j < k && rc == AURA_OK; j++)
                if (d[j].column == d[k].column && d[j].group == d[k].group && d[j].level == d[k].level) rc = AURA_ERR_SCHEMA;
    }
    for (uint32_t p = 0; rc == AURA_OK && p < npos; p++) if (!seen[p]) rc = AURA_ERR_SCHEMA;
    free(seen);
    return rc;
}

/* Helper: whether a key_stats column compares values unsigned (uint64 / dict id) vs signed int64 */
static inline int col_key_is_unsigned(const AuraColumn *c) {
    return c->phys_kind == AURA_KIND_STR || c->logical.type == AURA_T_UINT64;
}

/* The version a plan needs (its coding: the column descriptions, 5.5). A fact of the rows (AURA_BOOK_EMPTY_ROWS) is
   not part of a plan: a plan says how to code a table, and the next table may not have that fact. */
static uint8_t plan_version(const AuraSchema *s, const AuraDerived *derived) {
    uint8_t v = AURA_VERSION;
    for (uint32_t i = 0; i < s->num_columns; i++) {
        uint8_t c = AURA_VERSION;
        const uint8_t r = s->columns[i].role & AURA_ROLE_MASK;
        if (r == AURA_ROLE_GAP || r == AURA_ROLE_UNKNOWN) c = AURA_VERSION_11; /* gaps (7.10) */
        if (s->columns[i].logical.not_null) c = AURA_VERSION_11;               /* declared not null (3.3) */
        if (s->columns[i].column_flags & AURA_COL_KEY_STATS) c = AURA_VERSION_12; /* Format 1.2 (3.7) */
        if (col_has_places(&s->columns[i])) c = AURA_VERSION_MAX;               /* Format 1.3 (4.7) */
        if (c > v) v = c;
    }
    for (uint32_t k = 0; derived && k < s->num_derived; k++)
        if (derived[k].logical.not_null && v < AURA_VERSION_11) v = AURA_VERSION_11;
    return v;
}

/* The version byte a file of schema s needs (docs/SPEC.md 10): AURA_VERSION_MAX (14) when it uses Format 1.3
   features, AURA_VERSION_12 (13) for Format 1.2, AURA_VERSION_11 (12) for Format 1.1 features, else AURA_VERSION (11),
   which a Format 1.0 reader reads */
static uint8_t schema_version(const AuraSchema *s, const AuraDerived *derived) {
    uint8_t v = plan_version(s, derived);
    if (s->num_derived && (s->book_flags & AURA_BOOK_EMPTY_ROWS) && v < AURA_VERSION_11) v = AURA_VERSION_11;
    return v;
}

static void compute_deps_masks(const AuraSchema *s, AuraMask *deps) {
    int ladder_column = -1, primary_state_column = -1, snap_column = -1;
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        if (sl->pred_op == AURA_OP_LADDER && ladder_column < 0) ladder_column = (int)i;
        if (sl->pred_op == AURA_OP_STATE && primary_state_column < 0) primary_state_column = (int)i;
        if (sl->column_flags & AURA_COL_SNAP_CLEAR) snap_column = (int)i;
    }

    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        AuraMask m = {{0}};
        mask_set(&m, i);
        if (sl->ref_a != AURA_NO_COLUMN && sl->ref_a < i) mask_or(&m, &deps[sl->ref_a]);
        if (sl->ref_b != AURA_NO_COLUMN && sl->ref_b < i) mask_or(&m, &deps[sl->ref_b]);
        if (sl->ctx_column != AURA_NO_COLUMN && sl->ctx_column < i) mask_or(&m, &deps[sl->ctx_column]);
        if ((sl->column_flags & AURA_COL_OMIT_WHEN_ZERO) && sl->cond_column != AURA_NO_COLUMN && sl->cond_column < i)
            mask_or(&m, &deps[sl->cond_column]);
        if ((sl->pred_op == AURA_OP_LADDER || (sl->ctx_mode == AURA_CTX_DEPTH8 && sl->axis == 1)) &&
            snap_column >= 0 && (uint32_t)snap_column < i)
            mask_or(&m, &deps[snap_column]);
        if (sl->pred_op == AURA_OP_STATE) {
            if (ladder_column >= 0 && (uint32_t)ladder_column < i) mask_or(&m, &deps[ladder_column]);
            if (snap_column >= 0 && (uint32_t)snap_column < i) mask_or(&m, &deps[snap_column]);
        }
        deps[i] = m;
    }
    /* The STATE columns share one book (a snapshot clears a level for all of them at once, where the first one
       rests), so none of them is replayed without the others. The LADDER column decodes on its own: its level
       numbers come from the block's bytes, never from the book. */
    if (primary_state_column >= 0) {
        AuraMask set = {{0}}, joint = {{0}};
        for (uint32_t i = 0; i < s->num_columns; i++) {
            if (s->columns[i].pred_op != AURA_OP_STATE) continue;
            mask_set(&set, i);
            mask_or(&joint, &deps[i]);
        }
        /* Propagate to every column that depends on a member (including the members themselves) */
        for (uint32_t i = 0; i < s->num_columns; i++)
            if (mask_any_and(&deps[i], &set)) mask_or(&deps[i], &joint);
    }
}
