/**
 * @file store_cmd_json.c
 * `config json` and `config import <text|->`: the store's objects as one JSON object
 * keyed by name (`{"system.hostname":"norn-01","network.ip":"10.0.0.5",...}`), written
 * straight to the console through nornSerialize's JSON writer, and the way back through
 * its reader: every member whose name is an object is set with store_set(), the
 * value by the object's type (u8/u16/u32/i32 as numbers, bool as true/false, str as a
 * string, ip4 as "a.b.c.d", blob as hex). Objects without a name are keyed "0xHHHH".
 * `import` takes the text from the line or, as `-`, from `json buf`'s lines. Nothing is
 * saved: `config save` does that, `config diff` shows what changed. An extension of
 * `config` (store_cmd_setExt), compiled only with both nosh.mk and nornserialize.mk among
 * the application's MODULES, linked only when the application plugs it in.
 */
#include "store_cmd.h"
#include "norn_json.h"
#include "norn_serialize_cmd.h"

/** Longest value `import` can build and `json` can show as text (strings, blobs as hex);
    a longer blob is written as "(long)" and a longer string refused. The shell task's
    stack holds these. */
#ifndef STORE_CFG_JSON_VALUE
#define STORE_CFG_JSON_VALUE    64u
#endif


static uint32_t rd32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}


static void wr32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}


/* ---- json: the export -------------------------------------------------------------- */

static void putKey(norn_json_writer_t *w, const store_obj_t *pO)
{
    const char *name = store_cmd_nameOf(pO->id);
    if(name != NULL)
        norn_json_key(w, name);
    else
    {
        char key[6] = "0x";
        key[2] = "0123456789abcdef"[(pO->id >> 12) & 15u];
        key[3] = "0123456789abcdef"[(pO->id >> 8) & 15u];
        key[4] = "0123456789abcdef"[(pO->id >> 4) & 15u];
        key[5] = "0123456789abcdef"[pO->id & 15u];
        norn_json_keyn(w, key, 6);
    }
}


static void putValue(norn_json_writer_t *w, const store_obj_t *pO)
{
    const uint8_t *p = store_valuePtr(pO);
    char text[STORE_CFG_JSON_VALUE];
    size_t n = 0;
    uint8_t i;

    if(pO->len == 0)
    {
        norn_json_null(w);                      /* never set */
        return;
    }
    if(pO->type == STORE_BLOB  &&  pO->len > sizeof text / 2u)
    {
        norn_json_str(w, "(long)");
        return;
    }
    switch(pO->type)
    {
    case STORE_U8:   norn_json_uint(w, p[0]); break;
    case STORE_U16:  norn_json_uint(w, (uint32_t)p[0] | ((uint32_t)p[1] << 8)); break;
    case STORE_U32:  norn_json_uint(w, rd32le(p)); break;
    case STORE_I32:  norn_json_int(w, (int32_t)rd32le(p)); break;
    case STORE_BOOL: norn_json_bool(w, p[0] != 0); break;
    case STORE_STR:  norn_json_strn(w, (const char *)p, pO->len); break;
    case STORE_IP4:
        for(i = 0; i < 4u; ++i)
        {
            char dec[3];
            size_t k = 0;
            uint32_t v = p[i];
            if(i > 0) text[n++] = '.';
            do { dec[k++] = (char)('0' + v % 10u); v /= 10u; } while(v != 0);
            while(k > 0) text[n++] = dec[--k];
        }
        norn_json_strn(w, text, n);
        break;
    default:                                    /* blob: hex */
        for(i = 0; i < pO->len; ++i)
        {
            text[n++] = "0123456789abcdef"[p[i] >> 4];
            text[n++] = "0123456789abcdef"[p[i] & 15u];
        }
        norn_json_strn(w, text, n);
        break;
    }
}


static void cmdJson(void)
{
    norn_json_writer_t w;
    char out[32];
    uint8_t i;

    norn_json_writer_init(&w, out, sizeof out);
    norn_json_writer_flush_to(&w, norn_cmd_out, NULL);
    norn_json_begin_object(&w);
    for(i = 0; i < store_count(); ++i)
    {
        const store_obj_t *pO = store_objAt(i);
        putKey(&w, pO);
        putValue(&w, pO);
    }
    norn_json_end_object(&w);
    norn_cmd_out(out, w.len, NULL);
    nosh_putEol();
}


/* ---- import: the way back ------------------------------------------------------------- */

/* The value token as bytes of pO's type into buf; the length, or 0 if it does not fit
   the type. */
static uint8_t parseValue(const store_obj_t *pO, const norn_json_tok_t *t, uint8_t *buf)
{
    uint32_t v;
    int32_t iv;
    size_t i;

    switch(pO->type)
    {
    case STORE_U8: case STORE_U16: case STORE_U32:
        if(!norn_json_tok_uint(t, &v)  ||  (pO->type == STORE_U8  &&  v > 0xFFu)  ||  (pO->type == STORE_U16  &&  v > 0xFFFFu))
            return 0;
        wr32le(buf, v);
        return pO->maxLen;
    case STORE_I32:
        if(!norn_json_tok_int(t, &iv))
            return 0;
        wr32le(buf, (uint32_t)iv);
        return 4;
    case STORE_BOOL:
        if(t->type != NORN_JSON_TRUE  &&  t->type != NORN_JSON_FALSE)
            return 0;
        buf[0] = t->type == NORN_JSON_TRUE;
        return 1;
    case STORE_STR:
        if(t->type != NORN_JSON_STRING  ||  t->len > pO->maxLen  ||  t->len > STORE_CFG_JSON_VALUE)
            return 0;
        for(i = 0; i < t->len; ++i)
            buf[i] = (uint8_t)t->p[i];
        return (uint8_t)t->len;
    case STORE_IP4:
    {
        uint8_t octet = 0;
        if(t->type != NORN_JSON_STRING)
            return 0;
        v = 0;
        for(i = 0; i <= t->len; ++i)
        {
            const char c = i < t->len ? t->p[i] : '.';
            if(c >= '0'  &&  c <= '9')
            {
                v = v * 10u + (uint32_t)(c - '0');
                if(v > 255u) return 0;
            }
            else if(c == '.'  &&  octet < 4u)
            {
                buf[octet++] = (uint8_t)v;
                v = 0;
            }
            else
                return 0;
        }
        return octet == 4u ? 4u : 0u;
    }
    default:                                    /* blob: hex string */
    {
        uint8_t n = 0, hi = 0;
        if(t->type != NORN_JSON_STRING  ||  (t->len & 1u) != 0  ||  t->len / 2u > pO->maxLen  ||  t->len / 2u > STORE_CFG_JSON_VALUE)
            return 0;
        for(i = 0; i < t->len; ++i)
        {
            const char c = t->p[i];
            uint8_t d;
            if(c >= '0'  &&  c <= '9') d = (uint8_t)(c - '0');
            else if(c >= 'a'  &&  c <= 'f') d = (uint8_t)(c - 'a' + 10);
            else if(c >= 'A'  &&  c <= 'F') d = (uint8_t)(c - 'A' + 10);
            else return 0;
            if((i & 1u) == 0) hi = d; else buf[n++] = (uint8_t)((hi << 4) | d);
        }
        return n;
    }
    }
}


static void cmdImport(uint8_t argc, const char *const argv[])
{
    norn_json_reader_t r;
    norn_json_tok_t tok;
    uint8_t value[STORE_CFG_JSON_VALUE];
    size_t n;
    char *text = norn_cmd_text(argc, argv, 2, &n);
    uint8_t set = 0, refused = 0;
    int rc;

    if(text == NULL)
        return;
    norn_json_reader_init(&r, text, n);
    if((rc = norn_json_next(&r, &tok)) <= 0  ||  tok.type != NORN_JSON_OBJECT)
    {
        nosh_putsP(NOSH_STR("config import: not a JSON object"));
        nosh_putEol();
        return;
    }
    while((rc = norn_json_next(&r, &tok)) > 0  &&  tok.type == NORN_JSON_KEY)
    {
        const store_obj_t *pO = store_cmd_objByName(tok.p, tok.len);
        uint8_t len;
        norn_json_tok_t key = tok;
        if(pO == NULL  &&  tok.len == 6u  &&  tok.p[0] == '0'  &&  tok.p[1] == 'x')
        {
            /* "0xHHHH", the key the export gives an object without a name */
            uint32_t id = 0;
            size_t i;
            for(i = 2; i < 6u; ++i)
            {
                const char c = tok.p[i];
                id = (id << 4) | (uint32_t)(c >= 'a' ? c - 'a' + 10 : c >= 'A' ? c - 'A' + 10 : c - '0');
            }
            pO = store_objById((uint16_t)id);
        }
        if((rc = norn_json_next(&r, &tok)) <= 0)
            break;
        if(pO == NULL)
        {
            nosh_putsP(NOSH_STR("config import: unknown object "));
            norn_cmd_out(key.p, key.len, NULL);
            nosh_putEol();
            ++ refused;
        }
        else if(tok.type == NORN_JSON_NULL)
            ;                                   /* "never set": left as it is */
        else if((len = parseValue(pO, &tok, value)) == 0)
        {
            nosh_putsP(NOSH_STR("config import: bad value for "));
            norn_cmd_out(key.p, key.len, NULL);
            nosh_putEol();
            ++ refused;
        }
        else if(store_set(pO->id, value, len) != STORE_OK)
        {
            nosh_putsP(NOSH_STR("config import: refused "));
            norn_cmd_out(key.p, key.len, NULL);
            nosh_putEol();
            ++ refused;
        }
        else
            ++ set;
        if(tok.type == NORN_JSON_OBJECT  ||  tok.type == NORN_JSON_ARRAY)
        {
            /* a container as a value: not a store value, skipped with its contents */
            norn_json_reader_t *pr = &r;
            uint8_t depth = tok.depth;
            while((rc = norn_json_next(pr, &tok)) > 0  &&  !(tok.depth == depth  &&  (tok.type == NORN_JSON_OBJECT_END  ||  tok.type == NORN_JSON_ARRAY_END)))
                ;
            if(rc <= 0)
                break;
        }
    }
    if(rc < 0  ||  (rc > 0  &&  tok.type != NORN_JSON_OBJECT_END))
    {
        nosh_putsP(NOSH_STR("config import: not JSON at "));
        nosh_putU32((uint32_t)r.errPos);
        nosh_putEol();
    }
    if(rc >= 0  &&  norn_json_next(&r, &tok) != 0  &&  r.err != NORN_JSON_OK)
    {
        nosh_putsP(NOSH_STR("config import: text after the object at "));
        nosh_putU32((uint32_t)r.errPos);
        nosh_putEol();
    }
    nosh_putsP(NOSH_STR("imported "));
    nosh_putU32(set);
    nosh_putsP(NOSH_STR(" objects, "));
    nosh_putU32(refused);
    nosh_putsP(NOSH_STR(" refused; config diff shows them, config save keeps them"));
    nosh_putEol();
}


bool store_cmd_json(uint8_t argc, const char *const argv[])
{
    if(argc == 2  &&  nosh_strEqP(argv[1], NOSH_STR("json")))
        cmdJson();
    else if(argc >= 2  &&  nosh_strEqP(argv[1], NOSH_STR("import")))
        cmdImport(argc, argv);
    else
        return false;
    return true;
}
