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
                         uint8_t ref_a, uint8_t ref_b, uint8_t ctx_mode, uint8_t ctx_column) {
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
    sl->cond_column  = 0xFF;
    return idx;
}

/* The LADDER column of a book whose blocks carry a ladder mode byte (4.2): LADDER, a STATE column, groups and
   price keys; -1 when there is none. Ladder mode 2 (AURA_LADDER_LEAD, prefix flag AURA_F_LADDER_LEAD)
   exists only there. */
static int schema_book_ladder(const AuraSchema *s) {
    int lad = -1, st = 0;
    for (uint32_t i = 0; i < s->num_columns; i++) {
        if (s->columns[i].pred_op == AURA_OP_LADDER && lad < 0) lad = (int)i;
        st |= s->columns[i].pred_op == AURA_OP_STATE;
    }
    return (lad >= 0 && st && s->num_groups > 0 && s->key_mode == AURA_KEY_GROUP_PRICE) ? lad : -1;
}

static int validate_schema(const AuraSchema *s) {
    if (!s || s->num_columns == 0 || s->num_columns > AURA_MAX_COLUMNS) return AURA_ERR_SCHEMA;
    if (s->num_groups > AURA_MAX_GROUPS) return AURA_ERR_SCHEMA;
    int has_child = 0;
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        if (sl->phys_kind > AURA_KIND_STR) return AURA_ERR_SCHEMA;
        if (sl->axis > 1) return AURA_ERR_SCHEMA;
        if (sl->axis == 1) has_child = 1;
        if (sl->scale > 18 && sl->scale != 255) return AURA_ERR_SCHEMA;
        if (sl->pred_op > AURA_OP_FLOAT_EXPR && sl->pred_op != AURA_OP_AUTO) return AURA_ERR_SCHEMA;
        if (sl->ref_a != 0xFF && sl->ref_a >= i) return AURA_ERR_SCHEMA;
        if (sl->ref_b != 0xFF && sl->ref_b >= i) return AURA_ERR_SCHEMA;
        if (sl->ctx_column != 0xFF && sl->ctx_column >= i) return AURA_ERR_SCHEMA;
        if (sl->cond_column != 0xFF && sl->cond_column >= i) return AURA_ERR_SCHEMA;
        if ((sl->column_flags & AURA_COL_NULLABLE) && (sl->pred_op == AURA_OP_LADDER || sl->pred_op == AURA_OP_STATE))
            return AURA_ERR_SCHEMA;
        if (sl->column_flags & ~(AURA_COL_UNSIGNED | AURA_COL_NULLABLE | AURA_COL_OMIT_WHEN_ZERO | AURA_COL_SHIFT_M1 |
                               AURA_COL_SNAP_CLEAR | AURA_COL_EXCEPTIONS | AURA_COL_F32))
            return AURA_ERR_SCHEMA;
        if ((sl->column_flags & AURA_COL_F32) && sl->phys_kind != AURA_KIND_INT64) return AURA_ERR_SCHEMA;
        if (sl->pred_op == AURA_OP_FLOAT_EXPR &&  /* a raw double, or float32 bits */
            !((sl->phys_kind == AURA_KIND_FLOAT64 && sl->scale == 255) ||
              (sl->phys_kind == AURA_KIND_INT64 && (sl->column_flags & AURA_COL_F32))))
            return AURA_ERR_SCHEMA;
        /* Exceptions patch the values of a decimal float or an integer column; a book, omit or time column
           reads ticks */
        if ((sl->column_flags & AURA_COL_EXCEPTIONS) &&
            (!(sl->phys_kind == AURA_KIND_INT64 || (sl->phys_kind == AURA_KIND_FLOAT64 && sl->scale <= 18)) ||
             (sl->column_flags & AURA_COL_OMIT_WHEN_ZERO) ||
             sl->pred_op == AURA_OP_LADDER || sl->pred_op == AURA_OP_STATE || s->ts_column == (int16_t)i))
            return AURA_ERR_SCHEMA;
        if (sl->ctx_mode > AURA_CTX_PRICE_PATH5 && sl->ctx_mode != AURA_CTX_AUTO) return AURA_ERR_SCHEMA;
    }
    if (has_child && s->num_groups == 0) return AURA_ERR_SCHEMA;
    if (s->key_mode > AURA_KEY_DIRECT || s->profile > AURA_PROFILE_SMALL) return AURA_ERR_SCHEMA;
    if (s->block_target == 0 || s->block_target > (1u << 24)) return AURA_ERR_SCHEMA;

    /* Everything a predictor, context or condition reads must exist, lie on the same axis and hold integers:
       the encoder and decoder index these columns row by row without further checks. */
    int snap = -1, first_child = -1;
    for (uint32_t i = 0; i < s->num_columns; i++) {
        if (s->columns[i].axis == 1 && first_child < 0) first_child = (int)i;
        if (s->columns[i].column_flags & AURA_COL_SNAP_CLEAR) {
            if (snap >= 0) return AURA_ERR_SCHEMA;
            snap = (int)i;
        }
    }
    if (snap >= 0) {
        /* The snapshot flag is read while the child columns are coded, so it is a parent column before them */
        const AuraColumn *sn = &s->columns[snap];
        if (sn->axis != 0 || (sn->phys_kind != AURA_KIND_BOOL && sn->phys_kind != AURA_KIND_INT64)) return AURA_ERR_SCHEMA;
        if (first_child >= 0 && snap > first_child) return AURA_ERR_SCHEMA;
    }
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        uint8_t op = sl->pred_op, cm = sl->ctx_mode;
#define AURA_REF_OK(r) ((r) != 0xFF && s->columns[(r)].axis == sl->axis && s->columns[(r)].phys_kind != AURA_KIND_BYTES16)
        int need_a = (op == AURA_OP_SIGNED_STEP || op == AURA_OP_DIFF || op == AURA_OP_DIFF_PREV ||
                      op == AURA_OP_CLAMP_HI || op == AURA_OP_CLAMP_LO || op == AURA_OP_PRODUCT || op == AURA_OP_STATE ||
                      op == AURA_OP_KEY_STEP || op == AURA_OP_KEY_STATE || op == AURA_OP_DELTA_DIFF ||
                      op == AURA_OP_FLOAT_EXPR);
        int need_b = (op == AURA_OP_CLAMP_HI || op == AURA_OP_CLAMP_LO || op == AURA_OP_PRODUCT);
        if (need_a && !AURA_REF_OK(sl->ref_a)) return AURA_ERR_SCHEMA;
        if (need_b && !AURA_REF_OK(sl->ref_b)) return AURA_ERR_SCHEMA;
        if (op == AURA_OP_FLOAT_EXPR && sl->ref_b != 0xFF && !AURA_REF_OK(sl->ref_b)) return AURA_ERR_SCHEMA;
        if ((op == AURA_OP_LADDER || op == AURA_OP_STATE) && (sl->axis != 1 || s->num_groups == 0)) return AURA_ERR_SCHEMA;
        if (sl->phys_kind == AURA_KIND_BYTES16 && op != AURA_OP_RAW && op != AURA_OP_AUTO) return AURA_ERR_SCHEMA;
        if (op == AURA_OP_FLIP && sl->phys_kind != AURA_KIND_BOOL) return AURA_ERR_SCHEMA; /* FLIP keeps one bit */
        if (cm != AURA_CTX_NONE && cm != AURA_CTX_AUTO && cm != AURA_CTX_DEPTH8 && sl->ctx_column != 0xFF &&
            !AURA_REF_OK(sl->ctx_column))
            return AURA_ERR_SCHEMA;
        if (cm == AURA_CTX_DT_FLIP4 && sl->ref_a != 0xFF && !AURA_REF_OK(sl->ref_a)) return AURA_ERR_SCHEMA;
        if (sl->column_flags & AURA_COL_OMIT_WHEN_ZERO) {
            if (!AURA_REF_OK(sl->cond_column)) return AURA_ERR_SCHEMA;
            if (op != AURA_OP_RAW && op != AURA_OP_DIFF && op != AURA_OP_AUTO) return AURA_ERR_SCHEMA;
            if (sl->phys_kind == AURA_KIND_BYTES16) return AURA_ERR_SCHEMA;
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
        if (n_ladder > 1 || n_state > MAX_STATE_COLS) return AURA_ERR_SCHEMA;
        for (int i = first_book; i >= 0 && i <= last_book; i++) {
            uint8_t op = s->columns[i].pred_op;
            if (op != AURA_OP_LADDER && op != AURA_OP_STATE) return AURA_ERR_SCHEMA;
        }
    }
    if (s->ts_column >= 0) {
        if ((uint32_t)s->ts_column >= s->num_columns) return AURA_ERR_SCHEMA;
        const AuraColumn *ts = &s->columns[s->ts_column];
        if (ts->axis != 0 || (ts->phys_kind != AURA_KIND_INT64 && ts->phys_kind != AURA_KIND_FLOAT64))
            return AURA_ERR_SCHEMA;
    }
    return AURA_OK;
}

static void compute_deps_masks(const AuraSchema *s, AuraMask deps[AURA_MAX_COLUMNS]) {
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
        if (sl->ref_a != 0xFF && sl->ref_a < i) mask_or(&m, &deps[sl->ref_a]);
        if (sl->ref_b != 0xFF && sl->ref_b < i) mask_or(&m, &deps[sl->ref_b]);
        if (sl->ctx_column != 0xFF && sl->ctx_column < i) mask_or(&m, &deps[sl->ctx_column]);
        if ((sl->column_flags & AURA_COL_OMIT_WHEN_ZERO) && sl->cond_column != 0xFF && sl->cond_column < i)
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
    /* The STATE columns share one keyed table (an entry is made, emptied and evicted for all of them at once),
       so none of them can be replayed without the others. With price keys the LADDER column reads the best
       prices kept in that table and joins the set. */
    if (primary_state_column >= 0) {
        AuraMask set = {{0}}, joint = {{0}};
        for (uint32_t i = 0; i < s->num_columns; i++) {
            if (s->columns[i].pred_op != AURA_OP_STATE) continue;
            mask_set(&set, i);
            mask_or(&joint, &deps[i]);
        }
        if (ladder_column >= 0 && s->key_mode == AURA_KEY_GROUP_PRICE) {
            mask_set(&set, (uint32_t)ladder_column);
            mask_or(&joint, &deps[ladder_column]);
        }
        /* Propagate to every column that depends on a member (including the members themselves) */
        for (uint32_t i = 0; i < s->num_columns; i++)
            if (mask_any_and(&deps[i], &set)) mask_or(&deps[i], &joint);
    }
}
