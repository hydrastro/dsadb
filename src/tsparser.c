/* PostgreSQL 16's default text search parser (src/backend/tsearch/
 * wparser_def.c), ported: the same states, actions and token types, so
 * text splits into the tokens PostgreSQL makes of it. Character classes
 * are glibc's C.UTF-8 ones (iswalpha, iswspace ...), as a PostgreSQL
 * database in a UTF-8 locale reads them, and display widths are
 * PostgreSQL's (src/common/wchar.c, unicode_nonspacing_table.h).
 * PostgreSQL License; see DEPENDENCIES.md. */
#include "internal.h"
#include <ctype.h>

#define ASCIIWORD 1
#define WORD_T 2
#define NUMWORD 3
#define EMAIL 4
#define URL_T 5
#define HOST 6
#define SCIENTIFIC 7
#define VERSIONNUMBER 8
#define NUMPARTHWORD 9
#define PARTHWORD 10
#define ASCIIPARTHWORD 11
#define SPACE 12
#define TAG_T 13
#define PROTOCOL 14
#define NUMHWORD 15
#define ASCIIHWORD 16
#define HWORD 17
#define URLPATH 18
#define FILEPATH 19
#define DECIMAL_T 20
#define SIGNEDINT 21
#define UNSIGNEDINT 22
#define XMLENTITY 23

typedef enum {
    TPS_Base = 0, TPS_InNumWord, TPS_InAsciiWord, TPS_InWord, TPS_InUnsignedInt, TPS_InSignedIntFirst,
    TPS_InSignedInt, TPS_InSpace, TPS_InUDecimalFirst, TPS_InUDecimal, TPS_InDecimalFirst, TPS_InDecimal,
    TPS_InVerVersion, TPS_InSVerVersion, TPS_InVersionFirst, TPS_InVersion, TPS_InMantissaFirst,
    TPS_InMantissaSign, TPS_InMantissa, TPS_InXMLEntityFirst, TPS_InXMLEntity, TPS_InXMLEntityNumFirst,
    TPS_InXMLEntityNum, TPS_InXMLEntityHexNumFirst, TPS_InXMLEntityHexNum, TPS_InXMLEntityEnd, TPS_InTagFirst,
    TPS_InXMLBegin, TPS_InTagCloseFirst, TPS_InTagName, TPS_InTagBeginEnd, TPS_InTag, TPS_InTagEscapeK,
    TPS_InTagEscapeKK, TPS_InTagBackSleshed, TPS_InTagEnd, TPS_InCommentFirst, TPS_InCommentLast,
    TPS_InComment, TPS_InCloseCommentFirst, TPS_InCloseCommentLast, TPS_InCommentEnd, TPS_InHostFirstDomain,
    TPS_InHostDomainSecond, TPS_InHostDomain, TPS_InPortFirst, TPS_InPort, TPS_InHostFirstAN, TPS_InHost,
    TPS_InEmail, TPS_InFileFirst, TPS_InFileTwiddle, TPS_InPathFirst, TPS_InPathFirstFirst, TPS_InPathSecond,
    TPS_InFile, TPS_InFileNext, TPS_InURLPathFirst, TPS_InURLPathStart, TPS_InURLPath, TPS_InFURL,
    TPS_InProtocolFirst, TPS_InProtocolSecond, TPS_InProtocolEnd, TPS_InHyphenAsciiWordFirst,
    TPS_InHyphenAsciiWord, TPS_InHyphenWordFirst, TPS_InHyphenWord, TPS_InHyphenNumWordFirst,
    TPS_InHyphenNumWord, TPS_InHyphenDigitLookahead, TPS_InParseHyphen, TPS_InParseHyphenHyphen,
    TPS_InHyphenWordPart, TPS_InHyphenAsciiWordPart, TPS_InHyphenNumWordPart, TPS_InHyphenUnsignedInt,
    TPS_Null
} TParserState;

struct TParser;
typedef int (*TParserCharTest)(struct TParser *);
typedef void (*TParserSpecial)(struct TParser *);

typedef struct {
    TParserCharTest isclass;
    char c;
    unsigned short flags;
    TParserState tostate;
    int type;
    TParserSpecial special;
} TParserStateActionItem;

#define A_NEXT 0x0000
#define A_BINGO 0x0001
#define A_POP 0x0002
#define A_PUSH 0x0004
#define A_RERUN 0x0008
#define A_CLEAR 0x0010
#define A_MERGE 0x0020
#define A_CLRALL 0x0040

typedef struct TParserPosition {
    long posbyte;                  /* Position in bytes, */
    long poschar;                  /* and in characters. */
    long charlen;                  /* The current character's bytes. */
    long lenbytetoken;             /* The token so far, in bytes */
    long lenchartoken;             /* and in characters. */
    TParserState state;
    struct TParserPosition *prev;
    const TParserStateActionItem *pushedAtAction;
} TParserPosition;

/* What the parsers of one text share: memory, and freed positions. */
typedef struct TParserPool {
    db_ts_alloc_fn alloc;
    void *user;
    TParserPosition *free;
    int failed;
} TParserPool;

typedef struct TParser {
    const char *str;
    long lenstr;
    const unsigned long *wstr;     /* The characters, and a 0 after them. */
    TParserPool *pool;
    TParserPosition *state;
    int ignore, wanthost;
    char c;
    const char *token;
    long lenbytetoken, lenchartoken;
    int type;
} TParser;

static int TParserGet(TParser *prs);

static TParserPosition *newTParserPosition(TParserPool *pool, TParserPosition *prev)
{
    TParserPosition *res;
    if (pool->free) {
        res = pool->free;
        pool->free = res->prev;
    } else {
        res = (TParserPosition *)pool->alloc(pool->user, sizeof(TParserPosition));
        if (!res) {
            pool->failed = 1;
            return NULL;
        }
    }
    if (prev) memcpy(res, prev, sizeof(TParserPosition));
    else memset(res, 0, sizeof(TParserPosition));
    res->prev = prev;
    res->pushedAtAction = NULL;
    return res;
}

static void freeTParserPosition(TParserPool *pool, TParserPosition *p)
{
    p->prev = pool->free;
    pool->free = p;
}

static void TParserCopyInit(TParser *prs, const TParser *orig)
{
    memset(prs, 0, sizeof(*prs));
    prs->str = orig->str + orig->state->posbyte;
    prs->lenstr = orig->lenstr - orig->state->posbyte;
    prs->wstr = orig->wstr + orig->state->poschar;
    prs->pool = orig->pool;
    prs->state = newTParserPosition(prs->pool, NULL);
    if (prs->state) prs->state->state = TPS_Base;
}

static void TParserCopyClose(TParser *prs)
{
    TParserPosition *ptr;
    while (prs->state) {
        ptr = prs->state->prev;
        freeTParserPosition(prs->pool, prs->state);
        prs->state = ptr;
    }
}

/* ---- character classes ------------------------------------------------ */

typedef struct { unsigned long first, last; } code_range_t;

static const code_range_t alpha_ranges[] = {
    {0x41,0x5A},{0x61,0x7A},{0xAA,0xAA},{0xB5,0xB5},{0xBA,0xBA},{0xC0,0xD6},
    {0xD8,0xF6},{0xF8,0x2C1},{0x2C6,0x2D1},{0x2E0,0x2E4},{0x2EC,0x2EC},{0x2EE,0x2EE},
    {0x345,0x345},{0x370,0x374},{0x376,0x377},{0x37A,0x37D},{0x37F,0x37F},{0x386,0x386},
    {0x388,0x38A},{0x38C,0x38C},{0x38E,0x3A1},{0x3A3,0x3F5},{0x3F7,0x481},{0x48A,0x52F},
    {0x531,0x556},{0x559,0x559},{0x560,0x588},{0x5B0,0x5BD},{0x5BF,0x5BF},{0x5C1,0x5C2},
    {0x5C4,0x5C5},{0x5C7,0x5C7},{0x5D0,0x5EA},{0x5EF,0x5F2},{0x610,0x61A},{0x620,0x657},
    {0x659,0x669},{0x66E,0x6D3},{0x6D5,0x6DC},{0x6E1,0x6E8},{0x6ED,0x6FC},{0x6FF,0x6FF},
    {0x710,0x73F},{0x74D,0x7B1},{0x7C0,0x7EA},{0x7F4,0x7F5},{0x7FA,0x7FA},{0x800,0x817},
    {0x81A,0x82C},{0x840,0x858},{0x860,0x86A},{0x870,0x887},{0x889,0x88E},{0x8A0,0x8C9},
    {0x8D4,0x8DF},{0x8E3,0x8E9},{0x8F0,0x93B},{0x93D,0x94C},{0x94E,0x950},{0x955,0x963},
    {0x966,0x96F},{0x971,0x983},{0x985,0x98C},{0x98F,0x990},{0x993,0x9A8},{0x9AA,0x9B0},
    {0x9B2,0x9B2},{0x9B6,0x9B9},{0x9BD,0x9C4},{0x9C7,0x9C8},{0x9CB,0x9CC},{0x9CE,0x9CE},
    {0x9D7,0x9D7},{0x9DC,0x9DD},{0x9DF,0x9E3},{0x9E6,0x9F1},{0x9FC,0x9FC},{0xA01,0xA03},
    {0xA05,0xA0A},{0xA0F,0xA10},{0xA13,0xA28},{0xA2A,0xA30},{0xA32,0xA33},{0xA35,0xA36},
    {0xA38,0xA39},{0xA3E,0xA42},{0xA47,0xA48},{0xA4B,0xA4C},{0xA51,0xA51},{0xA59,0xA5C},
    {0xA5E,0xA5E},{0xA66,0xA75},{0xA81,0xA83},{0xA85,0xA8D},{0xA8F,0xA91},{0xA93,0xAA8},
    {0xAAA,0xAB0},{0xAB2,0xAB3},{0xAB5,0xAB9},{0xABD,0xAC5},{0xAC7,0xAC9},{0xACB,0xACC},
    {0xAD0,0xAD0},{0xAE0,0xAE3},{0xAE6,0xAEF},{0xAF9,0xAFC},{0xB01,0xB03},{0xB05,0xB0C},
    {0xB0F,0xB10},{0xB13,0xB28},{0xB2A,0xB30},{0xB32,0xB33},{0xB35,0xB39},{0xB3D,0xB44},
    {0xB47,0xB48},{0xB4B,0xB4C},{0xB56,0xB57},{0xB5C,0xB5D},{0xB5F,0xB63},{0xB66,0xB6F},
    {0xB71,0xB71},{0xB82,0xB83},{0xB85,0xB8A},{0xB8E,0xB90},{0xB92,0xB95},{0xB99,0xB9A},
    {0xB9C,0xB9C},{0xB9E,0xB9F},{0xBA3,0xBA4},{0xBA8,0xBAA},{0xBAE,0xBB9},{0xBBE,0xBC2},
    {0xBC6,0xBC8},{0xBCA,0xBCC},{0xBD0,0xBD0},{0xBD7,0xBD7},{0xBE6,0xBEF},{0xC00,0xC0C},
    {0xC0E,0xC10},{0xC12,0xC28},{0xC2A,0xC39},{0xC3D,0xC44},{0xC46,0xC48},{0xC4A,0xC4C},
    {0xC55,0xC56},{0xC58,0xC5A},{0xC5D,0xC5D},{0xC60,0xC63},{0xC66,0xC6F},{0xC80,0xC83},
    {0xC85,0xC8C},{0xC8E,0xC90},{0xC92,0xCA8},{0xCAA,0xCB3},{0xCB5,0xCB9},{0xCBD,0xCC4},
    {0xCC6,0xCC8},{0xCCA,0xCCC},{0xCD5,0xCD6},{0xCDD,0xCDE},{0xCE0,0xCE3},{0xCE6,0xCEF},
    {0xCF1,0xCF3},{0xD00,0xD0C},{0xD0E,0xD10},{0xD12,0xD3A},{0xD3D,0xD44},{0xD46,0xD48},
    {0xD4A,0xD4C},{0xD4E,0xD4E},{0xD54,0xD57},{0xD5F,0xD63},{0xD66,0xD6F},{0xD7A,0xD7F},
    {0xD81,0xD83},{0xD85,0xD96},{0xD9A,0xDB1},{0xDB3,0xDBB},{0xDBD,0xDBD},{0xDC0,0xDC6},
    {0xDCF,0xDD4},{0xDD6,0xDD6},{0xDD8,0xDDF},{0xDE6,0xDEF},{0xDF2,0xDF3},{0xE01,0xE3A},
    {0xE40,0xE46},{0xE4D,0xE4D},{0xE50,0xE59},{0xE81,0xE82},{0xE84,0xE84},{0xE86,0xE8A},
    {0xE8C,0xEA3},{0xEA5,0xEA5},{0xEA7,0xEB9},{0xEBB,0xEBD},{0xEC0,0xEC4},{0xEC6,0xEC6},
    {0xECD,0xECD},{0xED0,0xED9},{0xEDC,0xEDF},{0xF00,0xF00},{0xF20,0xF29},{0xF40,0xF47},
    {0xF49,0xF6C},{0xF71,0xF83},{0xF88,0xF97},{0xF99,0xFBC},{0x1000,0x1036},{0x1038,0x1038},
    {0x103B,0x1049},{0x1050,0x109D},{0x10A0,0x10C5},{0x10C7,0x10C7},{0x10CD,0x10CD},{0x10D0,0x10FA},
    {0x10FC,0x1248},{0x124A,0x124D},{0x1250,0x1256},{0x1258,0x1258},{0x125A,0x125D},{0x1260,0x1288},
    {0x128A,0x128D},{0x1290,0x12B0},{0x12B2,0x12B5},{0x12B8,0x12BE},{0x12C0,0x12C0},{0x12C2,0x12C5},
    {0x12C8,0x12D6},{0x12D8,0x1310},{0x1312,0x1315},{0x1318,0x135A},{0x1380,0x138F},{0x13A0,0x13F5},
    {0x13F8,0x13FD},{0x1401,0x166C},{0x166F,0x167F},{0x1681,0x169A},{0x16A0,0x16EA},{0x16EE,0x16F8},
    {0x1700,0x1713},{0x171F,0x1733},{0x1740,0x1753},{0x1760,0x176C},{0x176E,0x1770},{0x1772,0x1773},
    {0x1780,0x17B3},{0x17B6,0x17C8},{0x17D7,0x17D7},{0x17DC,0x17DC},{0x17E0,0x17E9},{0x1810,0x1819},
    {0x1820,0x1878},{0x1880,0x18AA},{0x18B0,0x18F5},{0x1900,0x191E},{0x1920,0x192B},{0x1930,0x1938},
    {0x1946,0x196D},{0x1970,0x1974},{0x1980,0x19AB},{0x19B0,0x19C9},{0x19D0,0x19D9},{0x1A00,0x1A1B},
    {0x1A20,0x1A5E},{0x1A61,0x1A74},{0x1A80,0x1A89},{0x1A90,0x1A99},{0x1AA7,0x1AA7},{0x1ABF,0x1AC0},
    {0x1ACC,0x1ACE},{0x1B00,0x1B33},{0x1B35,0x1B43},{0x1B45,0x1B4C},{0x1B50,0x1B59},{0x1B80,0x1BA9},
    {0x1BAC,0x1BE5},{0x1BE7,0x1BF1},{0x1C00,0x1C36},{0x1C40,0x1C49},{0x1C4D,0x1C7D},{0x1C80,0x1C88},
    {0x1C90,0x1CBA},{0x1CBD,0x1CBF},{0x1CE9,0x1CEC},{0x1CEE,0x1CF3},{0x1CF5,0x1CF6},{0x1CFA,0x1CFA},
    {0x1D00,0x1DBF},{0x1DE7,0x1DF4},{0x1E00,0x1F15},{0x1F18,0x1F1D},{0x1F20,0x1F45},{0x1F48,0x1F4D},
    {0x1F50,0x1F57},{0x1F59,0x1F59},{0x1F5B,0x1F5B},{0x1F5D,0x1F5D},{0x1F5F,0x1F7D},{0x1F80,0x1FB4},
    {0x1FB6,0x1FBC},{0x1FBE,0x1FBE},{0x1FC2,0x1FC4},{0x1FC6,0x1FCC},{0x1FD0,0x1FD3},{0x1FD6,0x1FDB},
    {0x1FE0,0x1FEC},{0x1FF2,0x1FF4},{0x1FF6,0x1FFC},{0x2071,0x2071},{0x207F,0x207F},{0x2090,0x209C},
    {0x2102,0x2102},{0x2107,0x2107},{0x210A,0x2113},{0x2115,0x2115},{0x2119,0x211D},{0x2124,0x2124},
    {0x2126,0x2126},{0x2128,0x2128},{0x212A,0x212D},{0x212F,0x2139},{0x213C,0x213F},{0x2145,0x2149},
    {0x214E,0x214E},{0x2160,0x2188},{0x24B6,0x24E9},{0x2C00,0x2CE4},{0x2CEB,0x2CEE},{0x2CF2,0x2CF3},
    {0x2D00,0x2D25},{0x2D27,0x2D27},{0x2D2D,0x2D2D},{0x2D30,0x2D67},{0x2D6F,0x2D6F},{0x2D80,0x2D96},
    {0x2DA0,0x2DA6},{0x2DA8,0x2DAE},{0x2DB0,0x2DB6},{0x2DB8,0x2DBE},{0x2DC0,0x2DC6},{0x2DC8,0x2DCE},
    {0x2DD0,0x2DD6},{0x2DD8,0x2DDE},{0x2DE0,0x2DFF},{0x2E2F,0x2E2F},{0x3005,0x3007},{0x3021,0x3029},
    {0x3031,0x3035},{0x3038,0x303C},{0x3041,0x3096},{0x309D,0x309F},{0x30A1,0x30FA},{0x30FC,0x30FF},
    {0x3105,0x312F},{0x3131,0x318E},{0x31A0,0x31BF},{0x31F0,0x31FF},{0x3400,0x4DBF},{0x4E00,0xA48C},
    {0xA4D0,0xA4FD},{0xA500,0xA60C},{0xA610,0xA62B},{0xA640,0xA66E},{0xA674,0xA67B},{0xA67F,0xA6EF},
    {0xA717,0xA71F},{0xA722,0xA788},{0xA78B,0xA7CA},{0xA7D0,0xA7D1},{0xA7D3,0xA7D3},{0xA7D5,0xA7D9},
    {0xA7F2,0xA805},{0xA807,0xA827},{0xA840,0xA873},{0xA880,0xA8C3},{0xA8C5,0xA8C5},{0xA8D0,0xA8D9},
    {0xA8F2,0xA8F7},{0xA8FB,0xA8FB},{0xA8FD,0xA92A},{0xA930,0xA952},{0xA960,0xA97C},{0xA980,0xA9B2},
    {0xA9B4,0xA9BF},{0xA9CF,0xA9D9},{0xA9E0,0xA9FE},{0xAA00,0xAA36},{0xAA40,0xAA4D},{0xAA50,0xAA59},
    {0xAA60,0xAA76},{0xAA7A,0xAABE},{0xAAC0,0xAAC0},{0xAAC2,0xAAC2},{0xAADB,0xAADD},{0xAAE0,0xAAEF},
    {0xAAF2,0xAAF5},{0xAB01,0xAB06},{0xAB09,0xAB0E},{0xAB11,0xAB16},{0xAB20,0xAB26},{0xAB28,0xAB2E},
    {0xAB30,0xAB5A},{0xAB5C,0xAB69},{0xAB70,0xABEA},{0xABF0,0xABF9},{0xAC00,0xD7A3},{0xD7B0,0xD7C6},
    {0xD7CB,0xD7FB},{0xF900,0xFA6D},{0xFA70,0xFAD9},{0xFB00,0xFB06},{0xFB13,0xFB17},{0xFB1D,0xFB28},
    {0xFB2A,0xFB36},{0xFB38,0xFB3C},{0xFB3E,0xFB3E},{0xFB40,0xFB41},{0xFB43,0xFB44},{0xFB46,0xFBB1},
    {0xFBD3,0xFD3D},{0xFD50,0xFD8F},{0xFD92,0xFDC7},{0xFDF0,0xFDFB},{0xFE70,0xFE74},{0xFE76,0xFEFC},
    {0xFF10,0xFF19},{0xFF21,0xFF3A},{0xFF41,0xFF5A},{0xFF66,0xFFBE},{0xFFC2,0xFFC7},{0xFFCA,0xFFCF},
    {0xFFD2,0xFFD7},{0xFFDA,0xFFDC},{0x10000,0x1000B},{0x1000D,0x10026},{0x10028,0x1003A},{0x1003C,0x1003D},
    {0x1003F,0x1004D},{0x10050,0x1005D},{0x10080,0x100FA},{0x10140,0x10174},{0x10280,0x1029C},{0x102A0,0x102D0},
    {0x10300,0x1031F},{0x1032D,0x1034A},{0x10350,0x1037A},{0x10380,0x1039D},{0x103A0,0x103C3},{0x103C8,0x103CF},
    {0x103D1,0x103D5},{0x10400,0x1049D},{0x104A0,0x104A9},{0x104B0,0x104D3},{0x104D8,0x104FB},{0x10500,0x10527},
    {0x10530,0x10563},{0x10570,0x1057A},{0x1057C,0x1058A},{0x1058C,0x10592},{0x10594,0x10595},{0x10597,0x105A1},
    {0x105A3,0x105B1},{0x105B3,0x105B9},{0x105BB,0x105BC},{0x10600,0x10736},{0x10740,0x10755},{0x10760,0x10767},
    {0x10780,0x10785},{0x10787,0x107B0},{0x107B2,0x107BA},{0x10800,0x10805},{0x10808,0x10808},{0x1080A,0x10835},
    {0x10837,0x10838},{0x1083C,0x1083C},{0x1083F,0x10855},{0x10860,0x10876},{0x10880,0x1089E},{0x108E0,0x108F2},
    {0x108F4,0x108F5},{0x10900,0x10915},{0x10920,0x10939},{0x10980,0x109B7},{0x109BE,0x109BF},{0x10A00,0x10A03},
    {0x10A05,0x10A06},{0x10A0C,0x10A13},{0x10A15,0x10A17},{0x10A19,0x10A35},{0x10A60,0x10A7C},{0x10A80,0x10A9C},
    {0x10AC0,0x10AC7},{0x10AC9,0x10AE4},{0x10B00,0x10B35},{0x10B40,0x10B55},{0x10B60,0x10B72},{0x10B80,0x10B91},
    {0x10C00,0x10C48},{0x10C80,0x10CB2},{0x10CC0,0x10CF2},{0x10D00,0x10D27},{0x10D30,0x10D39},{0x10E80,0x10EA9},
    {0x10EAB,0x10EAC},{0x10EB0,0x10EB1},{0x10F00,0x10F1C},{0x10F27,0x10F27},{0x10F30,0x10F45},{0x10F70,0x10F81},
    {0x10FB0,0x10FC4},{0x10FE0,0x10FF6},{0x11000,0x11045},{0x11066,0x1106F},{0x11071,0x11075},{0x11080,0x110B8},
    {0x110C2,0x110C2},{0x110D0,0x110E8},{0x110F0,0x110F9},{0x11100,0x11132},{0x11136,0x1113F},{0x11144,0x11147},
    {0x11150,0x11172},{0x11176,0x11176},{0x11180,0x111BF},{0x111C1,0x111C4},{0x111CE,0x111DA},{0x111DC,0x111DC},
    {0x11200,0x11211},{0x11213,0x11234},{0x11237,0x11237},{0x1123E,0x11241},{0x11280,0x11286},{0x11288,0x11288},
    {0x1128A,0x1128D},{0x1128F,0x1129D},{0x1129F,0x112A8},{0x112B0,0x112E8},{0x112F0,0x112F9},{0x11300,0x11303},
    {0x11305,0x1130C},{0x1130F,0x11310},{0x11313,0x11328},{0x1132A,0x11330},{0x11332,0x11333},{0x11335,0x11339},
    {0x1133D,0x11344},{0x11347,0x11348},{0x1134B,0x1134C},{0x11350,0x11350},{0x11357,0x11357},{0x1135D,0x11363},
    {0x11400,0x11441},{0x11443,0x11445},{0x11447,0x1144A},{0x11450,0x11459},{0x1145F,0x11461},{0x11480,0x114C1},
    {0x114C4,0x114C5},{0x114C7,0x114C7},{0x114D0,0x114D9},{0x11580,0x115B5},{0x115B8,0x115BE},{0x115D8,0x115DD},
    {0x11600,0x1163E},{0x11640,0x11640},{0x11644,0x11644},{0x11650,0x11659},{0x11680,0x116B5},{0x116B8,0x116B8},
    {0x116C0,0x116C9},{0x11700,0x1171A},{0x1171D,0x1172A},{0x11730,0x11739},{0x11740,0x11746},{0x11800,0x11838},
    {0x118A0,0x118E9},{0x118FF,0x11906},{0x11909,0x11909},{0x1190C,0x11913},{0x11915,0x11916},{0x11918,0x11935},
    {0x11937,0x11938},{0x1193B,0x1193C},{0x1193F,0x11942},{0x11950,0x11959},{0x119A0,0x119A7},{0x119AA,0x119D7},
    {0x119DA,0x119DF},{0x119E1,0x119E1},{0x119E3,0x119E4},{0x11A00,0x11A32},{0x11A35,0x11A3E},{0x11A50,0x11A97},
    {0x11A9D,0x11A9D},{0x11AB0,0x11AF8},{0x11C00,0x11C08},{0x11C0A,0x11C36},{0x11C38,0x11C3E},{0x11C40,0x11C40},
    {0x11C50,0x11C59},{0x11C72,0x11C8F},{0x11C92,0x11CA7},{0x11CA9,0x11CB6},{0x11D00,0x11D06},{0x11D08,0x11D09},
    {0x11D0B,0x11D36},{0x11D3A,0x11D3A},{0x11D3C,0x11D3D},{0x11D3F,0x11D41},{0x11D43,0x11D43},{0x11D46,0x11D47},
    {0x11D50,0x11D59},{0x11D60,0x11D65},{0x11D67,0x11D68},{0x11D6A,0x11D8E},{0x11D90,0x11D91},{0x11D93,0x11D96},
    {0x11D98,0x11D98},{0x11DA0,0x11DA9},{0x11EE0,0x11EF6},{0x11F00,0x11F10},{0x11F12,0x11F3A},{0x11F3E,0x11F40},
    {0x11F50,0x11F59},{0x11FB0,0x11FB0},{0x12000,0x12399},{0x12400,0x1246E},{0x12480,0x12543},{0x12F90,0x12FF0},
    {0x13000,0x1342F},{0x13441,0x13446},{0x14400,0x14646},{0x16800,0x16A38},{0x16A40,0x16A5E},{0x16A60,0x16A69},
    {0x16A70,0x16ABE},{0x16AC0,0x16AC9},{0x16AD0,0x16AED},{0x16B00,0x16B2F},{0x16B40,0x16B43},{0x16B50,0x16B59},
    {0x16B63,0x16B77},{0x16B7D,0x16B8F},{0x16E40,0x16E7F},{0x16F00,0x16F4A},{0x16F4F,0x16F87},{0x16F8F,0x16F9F},
    {0x16FE0,0x16FE1},{0x16FE3,0x16FE3},{0x16FF0,0x16FF1},{0x17000,0x187F7},{0x18800,0x18CD5},{0x18D00,0x18D08},
    {0x1AFF0,0x1AFF3},{0x1AFF5,0x1AFFB},{0x1AFFD,0x1AFFE},{0x1B000,0x1B122},{0x1B132,0x1B132},{0x1B150,0x1B152},
    {0x1B155,0x1B155},{0x1B164,0x1B167},{0x1B170,0x1B2FB},{0x1BC00,0x1BC6A},{0x1BC70,0x1BC7C},{0x1BC80,0x1BC88},
    {0x1BC90,0x1BC99},{0x1BC9E,0x1BC9E},{0x1D400,0x1D454},{0x1D456,0x1D49C},{0x1D49E,0x1D49F},{0x1D4A2,0x1D4A2},
    {0x1D4A5,0x1D4A6},{0x1D4A9,0x1D4AC},{0x1D4AE,0x1D4B9},{0x1D4BB,0x1D4BB},{0x1D4BD,0x1D4C3},{0x1D4C5,0x1D505},
    {0x1D507,0x1D50A},{0x1D50D,0x1D514},{0x1D516,0x1D51C},{0x1D51E,0x1D539},{0x1D53B,0x1D53E},{0x1D540,0x1D544},
    {0x1D546,0x1D546},{0x1D54A,0x1D550},{0x1D552,0x1D6A5},{0x1D6A8,0x1D6C0},{0x1D6C2,0x1D6DA},{0x1D6DC,0x1D6FA},
    {0x1D6FC,0x1D714},{0x1D716,0x1D734},{0x1D736,0x1D74E},{0x1D750,0x1D76E},{0x1D770,0x1D788},{0x1D78A,0x1D7A8},
    {0x1D7AA,0x1D7C2},{0x1D7C4,0x1D7CB},{0x1D7CE,0x1D7FF},{0x1DF00,0x1DF1E},{0x1DF25,0x1DF2A},{0x1E000,0x1E006},
    {0x1E008,0x1E018},{0x1E01B,0x1E021},{0x1E023,0x1E024},{0x1E026,0x1E02A},{0x1E030,0x1E06D},{0x1E08F,0x1E08F},
    {0x1E100,0x1E12C},{0x1E137,0x1E13D},{0x1E140,0x1E149},{0x1E14E,0x1E14E},{0x1E290,0x1E2AD},{0x1E2C0,0x1E2EB},
    {0x1E2F0,0x1E2F9},{0x1E4D0,0x1E4EB},{0x1E4F0,0x1E4F9},{0x1E7E0,0x1E7E6},{0x1E7E8,0x1E7EB},{0x1E7ED,0x1E7EE},
    {0x1E7F0,0x1E7FE},{0x1E800,0x1E8C4},{0x1E900,0x1E943},{0x1E947,0x1E947},{0x1E94B,0x1E94B},{0x1E950,0x1E959},
    {0x1EE00,0x1EE03},{0x1EE05,0x1EE1F},{0x1EE21,0x1EE22},{0x1EE24,0x1EE24},{0x1EE27,0x1EE27},{0x1EE29,0x1EE32},
    {0x1EE34,0x1EE37},{0x1EE39,0x1EE39},{0x1EE3B,0x1EE3B},{0x1EE42,0x1EE42},{0x1EE47,0x1EE47},{0x1EE49,0x1EE49},
    {0x1EE4B,0x1EE4B},{0x1EE4D,0x1EE4F},{0x1EE51,0x1EE52},{0x1EE54,0x1EE54},{0x1EE57,0x1EE57},{0x1EE59,0x1EE59},
    {0x1EE5B,0x1EE5B},{0x1EE5D,0x1EE5D},{0x1EE5F,0x1EE5F},{0x1EE61,0x1EE62},{0x1EE64,0x1EE64},{0x1EE67,0x1EE6A},
    {0x1EE6C,0x1EE72},{0x1EE74,0x1EE77},{0x1EE79,0x1EE7C},{0x1EE7E,0x1EE7E},{0x1EE80,0x1EE89},{0x1EE8B,0x1EE9B},
    {0x1EEA1,0x1EEA3},{0x1EEA5,0x1EEA9},{0x1EEAB,0x1EEBB},{0x1F130,0x1F149},{0x1F150,0x1F169},{0x1F170,0x1F189},
    {0x1FBF0,0x1FBF9},{0x20000,0x2A6DF},{0x2A700,0x2B739},{0x2B740,0x2B81D},{0x2B820,0x2CEA1},{0x2CEB0,0x2EBE0},
    {0x2EBF0,0x2EE5D},{0x2F800,0x2FA1D},{0x30000,0x3134A},{0x31350,0x323AF}
};

static const code_range_t space_ranges[] = {
    {0x9,0xD},{0x20,0x20},{0x1680,0x1680},{0x2000,0x2006},{0x2008,0x200A},{0x2028,0x2029},
    {0x205F,0x205F},{0x3000,0x3000}
};

static int in_ranges(const code_range_t *r, size_t n, unsigned long c)
{
    size_t lo, hi, mid;
    lo = 0;
    hi = n;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (c > r[mid].last) lo = mid + 1;
        else if (c < r[mid].first) hi = mid;
        else return 1;
    }
    return 0;
}

static unsigned long current(TParser *prs)
{
    return prs->wstr[prs->state->poschar];
}

static int iswalpha_c(unsigned long c)
{
    /* ASCII as the table has it, without the search. */
    if (c < 0x80) return ((c | 32) >= 'a' && (c | 32) <= 'z');
    return in_ranges(alpha_ranges, sizeof(alpha_ranges) / sizeof(alpha_ranges[0]), c);
}

static int iswspace_c(unsigned long c)
{
    if (c < 0x80) return c == ' ' || (c >= '\t' && c <= '\r');
    return in_ranges(space_ranges, sizeof(space_ranges) / sizeof(space_ranges[0]), c);
}

static int iswdigit_c(unsigned long c)
{
    return c >= '0' && c <= '9';
}

static int p_isalpha(TParser *prs) { return iswalpha_c(current(prs)); }
static int p_isdigit(TParser *prs) { return iswdigit_c(current(prs)); }
static int p_isalnum(TParser *prs) { return iswalpha_c(current(prs)) || iswdigit_c(current(prs)); }
static int p_isnotalnum(TParser *prs) { return !p_isalnum(prs); }
static int p_isspace(TParser *prs)
{
    return iswspace_c(current(prs));
}
static int p_isxdigit(TParser *prs)
{
    unsigned long c;
    c = current(prs);
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static int p_iseq(TParser *prs, char c)
{
    return prs->state->charlen == 1 && prs->str[prs->state->posbyte] == c;
}

static int p_isEOF(TParser *prs)
{
    return prs->state->posbyte == prs->lenstr || prs->state->charlen == 0;
}

static int p_iseqC(TParser *prs) { return p_iseq(prs, prs->c); }

static int p_isascii(TParser *prs)
{
    return prs->state->charlen == 1 && !((unsigned char)prs->str[prs->state->posbyte] & 0x80);
}

static int p_isasclet(TParser *prs) { return p_isascii(prs) && p_isalpha(prs); }

static int p_isurlchar(TParser *prs)
{
    char ch;
    if (prs->state->charlen != 1) return 0;
    ch = prs->str[prs->state->posbyte];
    if (ch <= 0x20 || ch >= 0x7F) return 0;
    switch (ch) {
    case '"': case '<': case '>': case '\\': case '^': case '`': case '{': case '|': case '}':
        return 0;
    default:
        return 1;
    }
}

static const code_range_t nonspacing[] = {
    {0x00AD,0x00AD},{0x0300,0x036F},{0x0483,0x0489},{0x0591,0x05BD},{0x05BF,0x05BF},{0x05C1,0x05C2},
    {0x05C4,0x05C5},{0x05C7,0x05C7},{0x0600,0x0605},{0x0610,0x061A},{0x061C,0x061C},{0x064B,0x065F},
    {0x0670,0x0670},{0x06D6,0x06DD},{0x06DF,0x06E4},{0x06E7,0x06E8},{0x06EA,0x06ED},{0x070F,0x070F},
    {0x0711,0x0711},{0x0730,0x074A},{0x07A6,0x07B0},{0x07EB,0x07F3},{0x07FD,0x07FD},{0x0816,0x0819},
    {0x081B,0x0823},{0x0825,0x0827},{0x0829,0x082D},{0x0859,0x085B},{0x0890,0x089F},{0x08CA,0x0902},
    {0x093A,0x093A},{0x093C,0x093C},{0x0941,0x0948},{0x094D,0x094D},{0x0951,0x0957},{0x0962,0x0963},
    {0x0981,0x0981},{0x09BC,0x09BC},{0x09C1,0x09C4},{0x09CD,0x09CD},{0x09E2,0x09E3},{0x09FE,0x0A02},
    {0x0A3C,0x0A3C},{0x0A41,0x0A51},{0x0A70,0x0A71},{0x0A75,0x0A75},{0x0A81,0x0A82},{0x0ABC,0x0ABC},
    {0x0AC1,0x0AC8},{0x0ACD,0x0ACD},{0x0AE2,0x0AE3},{0x0AFA,0x0B01},{0x0B3C,0x0B3C},{0x0B3F,0x0B3F},
    {0x0B41,0x0B44},{0x0B4D,0x0B56},{0x0B62,0x0B63},{0x0B82,0x0B82},{0x0BC0,0x0BC0},{0x0BCD,0x0BCD},
    {0x0C00,0x0C00},{0x0C04,0x0C04},{0x0C3C,0x0C3C},{0x0C3E,0x0C40},{0x0C46,0x0C56},{0x0C62,0x0C63},
    {0x0C81,0x0C81},{0x0CBC,0x0CBC},{0x0CBF,0x0CBF},{0x0CC6,0x0CC6},{0x0CCC,0x0CCD},{0x0CE2,0x0CE3},
    {0x0D00,0x0D01},{0x0D3B,0x0D3C},{0x0D41,0x0D44},{0x0D4D,0x0D4D},{0x0D62,0x0D63},{0x0D81,0x0D81},
    {0x0DCA,0x0DCA},{0x0DD2,0x0DD6},{0x0E31,0x0E31},{0x0E34,0x0E3A},{0x0E47,0x0E4E},{0x0EB1,0x0EB1},
    {0x0EB4,0x0EBC},{0x0EC8,0x0ECE},{0x0F18,0x0F19},{0x0F35,0x0F35},{0x0F37,0x0F37},{0x0F39,0x0F39},
    {0x0F71,0x0F7E},{0x0F80,0x0F84},{0x0F86,0x0F87},{0x0F8D,0x0FBC},{0x0FC6,0x0FC6},{0x102D,0x1030},
    {0x1032,0x1037},{0x1039,0x103A},{0x103D,0x103E},{0x1058,0x1059},{0x105E,0x1060},{0x1071,0x1074},
    {0x1082,0x1082},{0x1085,0x1086},{0x108D,0x108D},{0x109D,0x109D},{0x135D,0x135F},{0x1712,0x1714},
    {0x1732,0x1733},{0x1752,0x1753},{0x1772,0x1773},{0x17B4,0x17B5},{0x17B7,0x17BD},{0x17C6,0x17C6},
    {0x17C9,0x17D3},{0x17DD,0x17DD},{0x180B,0x180F},{0x1885,0x1886},{0x18A9,0x18A9},{0x1920,0x1922},
    {0x1927,0x1928},{0x1932,0x1932},{0x1939,0x193B},{0x1A17,0x1A18},{0x1A1B,0x1A1B},{0x1A56,0x1A56},
    {0x1A58,0x1A60},{0x1A62,0x1A62},{0x1A65,0x1A6C},{0x1A73,0x1A7F},{0x1AB0,0x1B03},{0x1B34,0x1B34},
    {0x1B36,0x1B3A},{0x1B3C,0x1B3C},{0x1B42,0x1B42},{0x1B6B,0x1B73},{0x1B80,0x1B81},{0x1BA2,0x1BA5},
    {0x1BA8,0x1BA9},{0x1BAB,0x1BAD},{0x1BE6,0x1BE6},{0x1BE8,0x1BE9},{0x1BED,0x1BED},{0x1BEF,0x1BF1},
    {0x1C2C,0x1C33},{0x1C36,0x1C37},{0x1CD0,0x1CD2},{0x1CD4,0x1CE0},{0x1CE2,0x1CE8},{0x1CED,0x1CED},
    {0x1CF4,0x1CF4},{0x1CF8,0x1CF9},{0x1DC0,0x1DFF},{0x200B,0x200F},{0x202A,0x202E},{0x2060,0x206F},
    {0x20D0,0x20F0},{0x2CEF,0x2CF1},{0x2D7F,0x2D7F},{0x2DE0,0x2DFF},{0x302A,0x302D},{0x3099,0x309A},
    {0xA66F,0xA672},{0xA674,0xA67D},{0xA69E,0xA69F},{0xA6F0,0xA6F1},{0xA802,0xA802},{0xA806,0xA806},
    {0xA80B,0xA80B},{0xA825,0xA826},{0xA82C,0xA82C},{0xA8C4,0xA8C5},{0xA8E0,0xA8F1},{0xA8FF,0xA8FF},
    {0xA926,0xA92D},{0xA947,0xA951},{0xA980,0xA982},{0xA9B3,0xA9B3},{0xA9B6,0xA9B9},{0xA9BC,0xA9BD},
    {0xA9E5,0xA9E5},{0xAA29,0xAA2E},{0xAA31,0xAA32},{0xAA35,0xAA36},{0xAA43,0xAA43},{0xAA4C,0xAA4C},
    {0xAA7C,0xAA7C},{0xAAB0,0xAAB0},{0xAAB2,0xAAB4},{0xAAB7,0xAAB8},{0xAABE,0xAABF},{0xAAC1,0xAAC1},
    {0xAAEC,0xAAED},{0xAAF6,0xAAF6},{0xABE5,0xABE5},{0xABE8,0xABE8},{0xABED,0xABED},{0xFB1E,0xFB1E},
    {0xFE00,0xFE0F},{0xFE20,0xFE2F},{0xFEFF,0xFEFF},{0xFFF9,0xFFFB},{0x101FD,0x101FD},{0x102E0,0x102E0},
    {0x10376,0x1037A},{0x10A01,0x10A0F},{0x10A38,0x10A3F},{0x10AE5,0x10AE6},{0x10D24,0x10D27},{0x10EAB,0x10EAC},
    {0x10EFD,0x10EFF},{0x10F46,0x10F50},{0x10F82,0x10F85},{0x11001,0x11001},{0x11038,0x11046},{0x11070,0x11070},
    {0x11073,0x11074},{0x1107F,0x11081},{0x110B3,0x110B6},{0x110B9,0x110BA},{0x110BD,0x110BD},{0x110C2,0x110CD},
    {0x11100,0x11102},{0x11127,0x1112B},{0x1112D,0x11134},{0x11173,0x11173},{0x11180,0x11181},{0x111B6,0x111BE},
    {0x111C9,0x111CC},{0x111CF,0x111CF},{0x1122F,0x11231},{0x11234,0x11234},{0x11236,0x11237},{0x1123E,0x1123E},
    {0x11241,0x11241},{0x112DF,0x112DF},{0x112E3,0x112EA},{0x11300,0x11301},{0x1133B,0x1133C},{0x11340,0x11340},
    {0x11366,0x11374},{0x11438,0x1143F},{0x11442,0x11444},{0x11446,0x11446},{0x1145E,0x1145E},{0x114B3,0x114B8},
    {0x114BA,0x114BA},{0x114BF,0x114C0},{0x114C2,0x114C3},{0x115B2,0x115B5},{0x115BC,0x115BD},{0x115BF,0x115C0},
    {0x115DC,0x115DD},{0x11633,0x1163A},{0x1163D,0x1163D},{0x1163F,0x11640},{0x116AB,0x116AB},{0x116AD,0x116AD},
    {0x116B0,0x116B5},{0x116B7,0x116B7},{0x1171D,0x1171F},{0x11722,0x11725},{0x11727,0x1172B},{0x1182F,0x11837},
    {0x11839,0x1183A},{0x1193B,0x1193C},{0x1193E,0x1193E},{0x11943,0x11943},{0x119D4,0x119DB},{0x119E0,0x119E0},
    {0x11A01,0x11A0A},{0x11A33,0x11A38},{0x11A3B,0x11A3E},{0x11A47,0x11A47},{0x11A51,0x11A56},{0x11A59,0x11A5B},
    {0x11A8A,0x11A96},{0x11A98,0x11A99},{0x11C30,0x11C3D},{0x11C3F,0x11C3F},{0x11C92,0x11CA7},{0x11CAA,0x11CB0},
    {0x11CB2,0x11CB3},{0x11CB5,0x11CB6},{0x11D31,0x11D45},{0x11D47,0x11D47},{0x11D90,0x11D91},{0x11D95,0x11D95},
    {0x11D97,0x11D97},{0x11EF3,0x11EF4},{0x11F00,0x11F01},{0x11F36,0x11F3A},{0x11F40,0x11F40},{0x11F42,0x11F42},
    {0x13430,0x13440},{0x13447,0x13455},{0x16AF0,0x16AF4},{0x16B30,0x16B36},{0x16F4F,0x16F4F},{0x16F8F,0x16F92},
    {0x16FE4,0x16FE4},{0x1BC9D,0x1BC9E},{0x1BCA0,0x1CF46},{0x1D167,0x1D169},{0x1D173,0x1D182},{0x1D185,0x1D18B},
    {0x1D1AA,0x1D1AD},{0x1D242,0x1D244},{0x1DA00,0x1DA36},{0x1DA3B,0x1DA6C},{0x1DA75,0x1DA75},{0x1DA84,0x1DA84},
    {0x1DA9B,0x1DAAF},{0x1E000,0x1E02A},{0x1E08F,0x1E08F},{0x1E130,0x1E136},{0x1E2AE,0x1E2AE},{0x1E2EC,0x1E2EF},
    {0x1E4EC,0x1E4EF},{0x1E8D0,0x1E8D6},{0x1E944,0x1E94A},{0xE0001,0xE01EF}
};

/* PostgreSQL's ucs_wcwidth, for the zero widths p_isspecial wants. */
static int zero_width(unsigned long c)
{
    /* Below U+0300 only the soft hyphen has no width, and NUL. */
    if (c < 0x300) return c == 0 || c == 0xAD;
    if (c < 0x20 || (c >= 0x7f && c < 0xa0) || c > 0x10ffff) return 0;
    return in_ranges(nonspacing, sizeof(nonspacing) / sizeof(nonspacing[0]), c);
}

/* utf8_to_unicode, as pg_utf_dsplen reads the character at s. */
static unsigned long utf8_char(const unsigned char *s)
{
    if ((*s & 0x80) == 0) return s[0];
    if ((*s & 0xe0) == 0xc0) return ((unsigned long)(s[0] & 0x1f) << 6) | (s[1] & 0x3f);
    if ((*s & 0xf0) == 0xe0)
        return ((unsigned long)(s[0] & 0x0f) << 12) | ((unsigned long)(s[1] & 0x3f) << 6) | (s[2] & 0x3f);
    if ((*s & 0xf8) == 0xf0)
        return ((unsigned long)(s[0] & 0x07) << 18) | ((unsigned long)(s[1] & 0x3f) << 12) |
               ((unsigned long)(s[2] & 0x3f) << 6) | (s[3] & 0x3f);
    return 0xffffffffUL;
}

/* Zero display width, or a spacing combining mark of several scripts:
 * no word breaker, though no letter either. */
static int p_isspecial(TParser *prs)
{
    static const unsigned long strange_letter[] = {
        0x0903, 0x093E, 0x093F, 0x0940, 0x0949, 0x094A, 0x094B, 0x094C, 0x0982, 0x0983, 
        0x09BE, 0x09BF, 0x09C0, 0x09C7, 0x09C8, 0x09CB, 0x09CC, 0x09D7, 0x0A03, 0x0A3E, 
        0x0A3F, 0x0A40, 0x0A83, 0x0ABE, 0x0ABF, 0x0AC0, 0x0AC9, 0x0ACB, 0x0ACC, 0x0B02, 
        0x0B03, 0x0B3E, 0x0B40, 0x0B47, 0x0B48, 0x0B4B, 0x0B4C, 0x0B57, 0x0BBE, 0x0BBF, 
        0x0BC1, 0x0BC2, 0x0BC6, 0x0BC7, 0x0BC8, 0x0BCA, 0x0BCB, 0x0BCC, 0x0BD7, 0x0C01, 
        0x0C02, 0x0C03, 0x0C41, 0x0C42, 0x0C43, 0x0C44, 0x0C82, 0x0C83, 0x0CBE, 0x0CC0, 
        0x0CC1, 0x0CC2, 0x0CC3, 0x0CC4, 0x0CC7, 0x0CC8, 0x0CCA, 0x0CCB, 0x0CD5, 0x0CD6, 
        0x0D02, 0x0D03, 0x0D3E, 0x0D3F, 0x0D40, 0x0D46, 0x0D47, 0x0D48, 0x0D4A, 0x0D4B, 
        0x0D4C, 0x0D57, 0x0D82, 0x0D83, 0x0DCF, 0x0DD0, 0x0DD1, 0x0DD8, 0x0DD9, 0x0DDA, 
        0x0DDB, 0x0DDC, 0x0DDD, 0x0DDE, 0x0DDF, 0x0DF2, 0x0DF3, 0x0F3E, 0x0F3F, 0x0F7F, 
        0x102B, 0x102C, 0x1031, 0x1038, 0x103B, 0x103C, 0x1056, 0x1057, 0x1062, 0x1063, 
        0x1064, 0x1067, 0x1068, 0x1069, 0x106A, 0x106B, 0x106C, 0x106D, 0x1083, 0x1084, 
        0x1087, 0x1088, 0x1089, 0x108A, 0x108B, 0x108C, 0x108F, 0x17B6, 0x17BE, 0x17BF, 
        0x17C0, 0x17C1, 0x17C2, 0x17C3, 0x17C4, 0x17C5, 0x17C7, 0x17C8, 0x1923, 0x1924, 
        0x1925, 0x1926, 0x1929, 0x192A, 0x192B, 0x1930, 0x1931, 0x1933, 0x1934, 0x1935, 
        0x1936, 0x1937, 0x1938, 0x19B0, 0x19B1, 0x19B2, 0x19B3, 0x19B4, 0x19B5, 0x19B6, 
        0x19B7, 0x19B8, 0x19B9, 0x19BA, 0x19BB, 0x19BC, 0x19BD, 0x19BE, 0x19BF, 0x19C0, 
        0x19C8, 0x19C9, 0x1A19, 0x1A1A, 0x1A1B, 0x1B04, 0x1B35, 0x1B3B, 0x1B3D, 0x1B3E, 
        0x1B3F, 0x1B40, 0x1B41, 0x1B43, 0x1B44, 0x1B82, 0x1BA1, 0x1BA6, 0x1BA7, 0x1BAA, 
        0x1C24, 0x1C25, 0x1C26, 0x1C27, 0x1C28, 0x1C29, 0x1C2A, 0x1C2B, 0x1C34, 0x1C35, 
        0xA823, 0xA824, 0xA827, 0xA880, 0xA881, 0xA8B4, 0xA8B5, 0xA8B6, 0xA8B7, 0xA8B8, 
        0xA8B9, 0xA8BA, 0xA8BB, 0xA8BC, 0xA8BD, 0xA8BE, 0xA8BF, 0xA8C0, 0xA8C1, 0xA8C2, 
        0xA8C3, 0xA952, 0xA953, 0xAA2F, 0xAA30, 0xAA33, 0xAA34, 0xAA4D
    };
    size_t lo, hi, mid;
    unsigned long c;
    /* The character as pg_dsplen reads it; at the end, the terminating
     * NUL, of zero width. */
    c = current(prs);
    if (zero_width(c)) return 1;
    lo = 0;
    hi = sizeof(strange_letter) / sizeof(strange_letter[0]);
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (strange_letter[mid] == c) return 1;
        if (strange_letter[mid] < c) lo = mid + 1;
        else hi = mid;
    }
    return 0;
}

static int ascii_ncasecmp(const char *a, const char *b, size_t n)
{
    size_t i;
    int x, y;
    for (i = 0; i < n; i++) {
        x = (unsigned char)a[i];
        y = (unsigned char)b[i];
        if (x >= 'A' && x <= 'Z') x += 'a' - 'A';
        if (y >= 'A' && y <= 'Z') y += 'a' - 'A';
        if (x != y) return x - y;
        if (!x) return 0;
    }
    return 0;
}

static void SpecialTags(TParser *prs)
{
    switch (prs->state->lenchartoken) {
    case 8:
        if (!ascii_ncasecmp(prs->token, "</script", 8)) prs->ignore = 0;
        break;
    case 7:
        if (!ascii_ncasecmp(prs->token, "</style", 7)) prs->ignore = 0;
        else if (!ascii_ncasecmp(prs->token, "<script", 7)) prs->ignore = 1;
        break;
    case 6:
        if (!ascii_ncasecmp(prs->token, "<style", 6)) prs->ignore = 1;
        break;
    default:
        break;
    }
}

static void SpecialFURL(TParser *prs)
{
    prs->wanthost = 1;
    prs->state->posbyte -= prs->state->lenbytetoken;
    prs->state->poschar -= prs->state->lenchartoken;
}

static void SpecialHyphen(TParser *prs)
{
    prs->state->posbyte -= prs->state->lenbytetoken;
    prs->state->poschar -= prs->state->lenchartoken;
}

static void SpecialVerVersion(TParser *prs)
{
    prs->state->posbyte -= prs->state->lenbytetoken;
    prs->state->poschar -= prs->state->lenchartoken;
    prs->state->lenbytetoken = 0;
    prs->state->lenchartoken = 0;
}

static int p_isstophost(TParser *prs)
{
    if (prs->wanthost) {
        prs->wanthost = 0;
        return 1;
    }
    return 0;
}

static int p_isignore(TParser *prs)
{
    return prs->ignore;
}

/* The tests below run a parser from here: whether a host follows, or a
 * URL path. Their recursion is bounded by the text's length. */
static int p_ishost(TParser *prs)
{
    TParser tmp;
    int res;
    res = 0;
    TParserCopyInit(&tmp, prs);
    if (!tmp.state) return 0;
    tmp.wanthost = 1;
    if (TParserGet(&tmp) && tmp.type == HOST) {
        prs->state->posbyte += tmp.lenbytetoken;
        prs->state->poschar += tmp.lenchartoken;
        prs->state->lenbytetoken += tmp.lenbytetoken;
        prs->state->lenchartoken += tmp.lenchartoken;
        prs->state->charlen = tmp.state->charlen;
        res = 1;
    }
    TParserCopyClose(&tmp);
    return res;
}

static int p_isURLPath(TParser *prs)
{
    TParser tmp;
    TParserPosition *pushed;
    int res;
    res = 0;
    TParserCopyInit(&tmp, prs);
    if (!tmp.state) return 0;
    pushed = newTParserPosition(tmp.pool, tmp.state);
    if (!pushed) {
        TParserCopyClose(&tmp);
        return 0;
    }
    tmp.state = pushed;
    tmp.state->state = TPS_InURLPathFirst;
    if (TParserGet(&tmp) && tmp.type == URLPATH) {
        prs->state->posbyte += tmp.lenbytetoken;
        prs->state->poschar += tmp.lenchartoken;
        prs->state->lenbytetoken += tmp.lenbytetoken;
        prs->state->lenchartoken += tmp.lenchartoken;
        prs->state->charlen = tmp.state->charlen;
        res = 1;
    }
    TParserCopyClose(&tmp);
    return res;
}

/* ---- states ------------------------------------------------------------ */

static const TParserStateActionItem actionTPS_Base[] = {
    {p_isEOF, 0, A_NEXT, TPS_Null, 0, NULL},
    {p_iseqC, '<', A_PUSH, TPS_InTagFirst, 0, NULL},
    {p_isignore, 0, A_NEXT, TPS_InSpace, 0, NULL},
    {p_isasclet, 0, A_NEXT, TPS_InAsciiWord, 0, NULL},
    {p_isalpha, 0, A_NEXT, TPS_InWord, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InUnsignedInt, 0, NULL},
    {p_iseqC, '-', A_PUSH, TPS_InSignedIntFirst, 0, NULL},
    {p_iseqC, '+', A_PUSH, TPS_InSignedIntFirst, 0, NULL},
    {p_iseqC, '&', A_PUSH, TPS_InXMLEntityFirst, 0, NULL},
    {p_iseqC, '~', A_PUSH, TPS_InFileTwiddle, 0, NULL},
    {p_iseqC, '/', A_PUSH, TPS_InFileFirst, 0, NULL},
    {p_iseqC, '.', A_PUSH, TPS_InPathFirstFirst, 0, NULL},
    {NULL, 0, A_NEXT, TPS_InSpace, 0, NULL}
};


static const TParserStateActionItem actionTPS_InNumWord[] = {
    {p_isEOF, 0, A_BINGO, TPS_Base, NUMWORD, NULL},
    {p_isalnum, 0, A_NEXT, TPS_InNumWord, 0, NULL},
    {p_isspecial, 0, A_NEXT, TPS_InNumWord, 0, NULL},
    {p_iseqC, '@', A_PUSH, TPS_InEmail, 0, NULL},
    {p_iseqC, '/', A_PUSH, TPS_InFileFirst, 0, NULL},
    {p_iseqC, '.', A_PUSH, TPS_InFileNext, 0, NULL},
    {p_iseqC, '-', A_PUSH, TPS_InHyphenNumWordFirst, 0, NULL},
    {NULL, 0, A_BINGO, TPS_Base, NUMWORD, NULL}
};

static const TParserStateActionItem actionTPS_InAsciiWord[] = {
    {p_isEOF, 0, A_BINGO, TPS_Base, ASCIIWORD, NULL},
    {p_isasclet, 0, A_NEXT, TPS_Null, 0, NULL},
    {p_iseqC, '.', A_PUSH, TPS_InHostFirstDomain, 0, NULL},
    {p_iseqC, '.', A_PUSH, TPS_InFileNext, 0, NULL},
    {p_iseqC, '-', A_PUSH, TPS_InHostFirstAN, 0, NULL},
    {p_iseqC, '-', A_PUSH, TPS_InHyphenAsciiWordFirst, 0, NULL},
    {p_iseqC, '_', A_PUSH, TPS_InHostFirstAN, 0, NULL},
    {p_iseqC, '@', A_PUSH, TPS_InEmail, 0, NULL},
    {p_iseqC, ':', A_PUSH, TPS_InProtocolFirst, 0, NULL},
    {p_iseqC, '/', A_PUSH, TPS_InFileFirst, 0, NULL},
    {p_isdigit, 0, A_PUSH, TPS_InHost, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InNumWord, 0, NULL},
    {p_isalpha, 0, A_NEXT, TPS_InWord, 0, NULL},
    {p_isspecial, 0, A_NEXT, TPS_InWord, 0, NULL},
    {NULL, 0, A_BINGO, TPS_Base, ASCIIWORD, NULL}
};

static const TParserStateActionItem actionTPS_InWord[] = {
    {p_isEOF, 0, A_BINGO, TPS_Base, WORD_T, NULL},
    {p_isalpha, 0, A_NEXT, TPS_Null, 0, NULL},
    {p_isspecial, 0, A_NEXT, TPS_Null, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InNumWord, 0, NULL},
    {p_iseqC, '-', A_PUSH, TPS_InHyphenWordFirst, 0, NULL},
    {NULL, 0, A_BINGO, TPS_Base, WORD_T, NULL}
};

static const TParserStateActionItem actionTPS_InUnsignedInt[] = {
    {p_isEOF, 0, A_BINGO, TPS_Base, UNSIGNEDINT, NULL},
    {p_isdigit, 0, A_NEXT, TPS_Null, 0, NULL},
    {p_iseqC, '.', A_PUSH, TPS_InHostFirstDomain, 0, NULL},
    {p_iseqC, '.', A_PUSH, TPS_InUDecimalFirst, 0, NULL},
    {p_iseqC, 'e', A_PUSH, TPS_InMantissaFirst, 0, NULL},
    {p_iseqC, 'E', A_PUSH, TPS_InMantissaFirst, 0, NULL},
    {p_iseqC, '-', A_PUSH, TPS_InHostFirstAN, 0, NULL},
    {p_iseqC, '_', A_PUSH, TPS_InHostFirstAN, 0, NULL},
    {p_iseqC, '@', A_PUSH, TPS_InEmail, 0, NULL},
    {p_isasclet, 0, A_PUSH, TPS_InHost, 0, NULL},
    {p_isalpha, 0, A_NEXT, TPS_InNumWord, 0, NULL},
    {p_isspecial, 0, A_NEXT, TPS_InNumWord, 0, NULL},
    {p_iseqC, '/', A_PUSH, TPS_InFileFirst, 0, NULL},
    {NULL, 0, A_BINGO, TPS_Base, UNSIGNEDINT, NULL}
};

static const TParserStateActionItem actionTPS_InSignedIntFirst[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isdigit, 0, A_NEXT | A_CLEAR, TPS_InSignedInt, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InSignedInt[] = {
    {p_isEOF, 0, A_BINGO, TPS_Base, SIGNEDINT, NULL},
    {p_isdigit, 0, A_NEXT, TPS_Null, 0, NULL},
    {p_iseqC, '.', A_PUSH, TPS_InDecimalFirst, 0, NULL},
    {p_iseqC, 'e', A_PUSH, TPS_InMantissaFirst, 0, NULL},
    {p_iseqC, 'E', A_PUSH, TPS_InMantissaFirst, 0, NULL},
    {NULL, 0, A_BINGO, TPS_Base, SIGNEDINT, NULL}
};

static const TParserStateActionItem actionTPS_InSpace[] = {
    {p_isEOF, 0, A_BINGO, TPS_Base, SPACE, NULL},
    {p_iseqC, '<', A_BINGO, TPS_Base, SPACE, NULL},
    {p_isignore, 0, A_NEXT, TPS_Null, 0, NULL},
    {p_iseqC, '-', A_BINGO, TPS_Base, SPACE, NULL},
    {p_iseqC, '+', A_BINGO, TPS_Base, SPACE, NULL},
    {p_iseqC, '&', A_BINGO, TPS_Base, SPACE, NULL},
    {p_iseqC, '/', A_BINGO, TPS_Base, SPACE, NULL},
    {p_isnotalnum, 0, A_NEXT, TPS_InSpace, 0, NULL},
    {NULL, 0, A_BINGO, TPS_Base, SPACE, NULL}
};

static const TParserStateActionItem actionTPS_InUDecimalFirst[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isdigit, 0, A_CLEAR, TPS_InUDecimal, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InUDecimal[] = {
    {p_isEOF, 0, A_BINGO, TPS_Base, DECIMAL_T, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InUDecimal, 0, NULL},
    {p_iseqC, '.', A_PUSH, TPS_InVersionFirst, 0, NULL},
    {p_iseqC, 'e', A_PUSH, TPS_InMantissaFirst, 0, NULL},
    {p_iseqC, 'E', A_PUSH, TPS_InMantissaFirst, 0, NULL},
    {NULL, 0, A_BINGO, TPS_Base, DECIMAL_T, NULL}
};

static const TParserStateActionItem actionTPS_InDecimalFirst[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isdigit, 0, A_CLEAR, TPS_InDecimal, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InDecimal[] = {
    {p_isEOF, 0, A_BINGO, TPS_Base, DECIMAL_T, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InDecimal, 0, NULL},
    {p_iseqC, '.', A_PUSH, TPS_InVerVersion, 0, NULL},
    {p_iseqC, 'e', A_PUSH, TPS_InMantissaFirst, 0, NULL},
    {p_iseqC, 'E', A_PUSH, TPS_InMantissaFirst, 0, NULL},
    {NULL, 0, A_BINGO, TPS_Base, DECIMAL_T, NULL}
};

static const TParserStateActionItem actionTPS_InVerVersion[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isdigit, 0, A_RERUN, TPS_InSVerVersion, 0, SpecialVerVersion},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InSVerVersion[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isdigit, 0, A_BINGO | A_CLRALL, TPS_InUnsignedInt, SPACE, NULL},
    {NULL, 0, A_NEXT, TPS_Null, 0, NULL}
};


static const TParserStateActionItem actionTPS_InVersionFirst[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isdigit, 0, A_CLEAR, TPS_InVersion, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InVersion[] = {
    {p_isEOF, 0, A_BINGO, TPS_Base, VERSIONNUMBER, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InVersion, 0, NULL},
    {p_iseqC, '.', A_PUSH, TPS_InVersionFirst, 0, NULL},
    {NULL, 0, A_BINGO, TPS_Base, VERSIONNUMBER, NULL}
};

static const TParserStateActionItem actionTPS_InMantissaFirst[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isdigit, 0, A_CLEAR, TPS_InMantissa, 0, NULL},
    {p_iseqC, '+', A_NEXT, TPS_InMantissaSign, 0, NULL},
    {p_iseqC, '-', A_NEXT, TPS_InMantissaSign, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InMantissaSign[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isdigit, 0, A_CLEAR, TPS_InMantissa, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InMantissa[] = {
    {p_isEOF, 0, A_BINGO, TPS_Base, SCIENTIFIC, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InMantissa, 0, NULL},
    {NULL, 0, A_BINGO, TPS_Base, SCIENTIFIC, NULL}
};

static const TParserStateActionItem actionTPS_InXMLEntityFirst[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_iseqC, '#', A_NEXT, TPS_InXMLEntityNumFirst, 0, NULL},
    {p_isasclet, 0, A_NEXT, TPS_InXMLEntity, 0, NULL},
    {p_iseqC, ':', A_NEXT, TPS_InXMLEntity, 0, NULL},
    {p_iseqC, '_', A_NEXT, TPS_InXMLEntity, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InXMLEntity[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isalnum, 0, A_NEXT, TPS_InXMLEntity, 0, NULL},
    {p_iseqC, ':', A_NEXT, TPS_InXMLEntity, 0, NULL},
    {p_iseqC, '_', A_NEXT, TPS_InXMLEntity, 0, NULL},
    {p_iseqC, '.', A_NEXT, TPS_InXMLEntity, 0, NULL},
    {p_iseqC, '-', A_NEXT, TPS_InXMLEntity, 0, NULL},
    {p_iseqC, ';', A_NEXT, TPS_InXMLEntityEnd, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InXMLEntityNumFirst[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_iseqC, 'x', A_NEXT, TPS_InXMLEntityHexNumFirst, 0, NULL},
    {p_iseqC, 'X', A_NEXT, TPS_InXMLEntityHexNumFirst, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InXMLEntityNum, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InXMLEntityHexNumFirst[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isxdigit, 0, A_NEXT, TPS_InXMLEntityHexNum, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InXMLEntityNum[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InXMLEntityNum, 0, NULL},
    {p_iseqC, ';', A_NEXT, TPS_InXMLEntityEnd, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InXMLEntityHexNum[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isxdigit, 0, A_NEXT, TPS_InXMLEntityHexNum, 0, NULL},
    {p_iseqC, ';', A_NEXT, TPS_InXMLEntityEnd, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InXMLEntityEnd[] = {
    {NULL, 0, A_BINGO | A_CLEAR, TPS_Base, XMLENTITY, NULL}
};

static const TParserStateActionItem actionTPS_InTagFirst[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_iseqC, '/', A_PUSH, TPS_InTagCloseFirst, 0, NULL},
    {p_iseqC, '!', A_PUSH, TPS_InCommentFirst, 0, NULL},
    {p_iseqC, '?', A_PUSH, TPS_InXMLBegin, 0, NULL},
    {p_isasclet, 0, A_PUSH, TPS_InTagName, 0, NULL},
    {p_iseqC, ':', A_PUSH, TPS_InTagName, 0, NULL},
    {p_iseqC, '_', A_PUSH, TPS_InTagName, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InXMLBegin[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    /* <?xml ... */
    /* XXX do we wants states for the m and l ?  Right now this accepts <?xZ */
    {p_iseqC, 'x', A_NEXT, TPS_InTag, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InTagCloseFirst[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isasclet, 0, A_NEXT, TPS_InTagName, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InTagName[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    /* <br/> case */
    {p_iseqC, '/', A_NEXT, TPS_InTagBeginEnd, 0, NULL},
    {p_iseqC, '>', A_NEXT, TPS_InTagEnd, 0, SpecialTags},
    {p_isspace, 0, A_NEXT, TPS_InTag, 0, SpecialTags},
    {p_isalnum, 0, A_NEXT, TPS_Null, 0, NULL},
    {p_iseqC, ':', A_NEXT, TPS_Null, 0, NULL},
    {p_iseqC, '_', A_NEXT, TPS_Null, 0, NULL},
    {p_iseqC, '.', A_NEXT, TPS_Null, 0, NULL},
    {p_iseqC, '-', A_NEXT, TPS_Null, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InTagBeginEnd[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_iseqC, '>', A_NEXT, TPS_InTagEnd, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InTag[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_iseqC, '>', A_NEXT, TPS_InTagEnd, 0, SpecialTags},
    {p_iseqC, '\'', A_NEXT, TPS_InTagEscapeK, 0, NULL},
    {p_iseqC, '"', A_NEXT, TPS_InTagEscapeKK, 0, NULL},
    {p_isasclet, 0, A_NEXT, TPS_Null, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_Null, 0, NULL},
    {p_iseqC, '=', A_NEXT, TPS_Null, 0, NULL},
    {p_iseqC, '-', A_NEXT, TPS_Null, 0, NULL},
    {p_iseqC, '_', A_NEXT, TPS_Null, 0, NULL},
    {p_iseqC, '#', A_NEXT, TPS_Null, 0, NULL},
    {p_iseqC, '/', A_NEXT, TPS_Null, 0, NULL},
    {p_iseqC, ':', A_NEXT, TPS_Null, 0, NULL},
    {p_iseqC, '.', A_NEXT, TPS_Null, 0, NULL},
    {p_iseqC, '&', A_NEXT, TPS_Null, 0, NULL},
    {p_iseqC, '?', A_NEXT, TPS_Null, 0, NULL},
    {p_iseqC, '%', A_NEXT, TPS_Null, 0, NULL},
    {p_iseqC, '~', A_NEXT, TPS_Null, 0, NULL},
    {p_isspace, 0, A_NEXT, TPS_Null, 0, SpecialTags},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InTagEscapeK[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_iseqC, '\\', A_PUSH, TPS_InTagBackSleshed, 0, NULL},
    {p_iseqC, '\'', A_NEXT, TPS_InTag, 0, NULL},
    {NULL, 0, A_NEXT, TPS_InTagEscapeK, 0, NULL}
};

static const TParserStateActionItem actionTPS_InTagEscapeKK[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_iseqC, '\\', A_PUSH, TPS_InTagBackSleshed, 0, NULL},
    {p_iseqC, '"', A_NEXT, TPS_InTag, 0, NULL},
    {NULL, 0, A_NEXT, TPS_InTagEscapeKK, 0, NULL}
};

static const TParserStateActionItem actionTPS_InTagBackSleshed[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {NULL, 0, A_MERGE, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InTagEnd[] = {
    {NULL, 0, A_BINGO | A_CLRALL, TPS_Base, TAG_T, NULL}
};

static const TParserStateActionItem actionTPS_InCommentFirst[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_iseqC, '-', A_NEXT, TPS_InCommentLast, 0, NULL},
    /* <!DOCTYPE ...> */
    {p_iseqC, 'D', A_NEXT, TPS_InTag, 0, NULL},
    {p_iseqC, 'd', A_NEXT, TPS_InTag, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InCommentLast[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_iseqC, '-', A_NEXT, TPS_InComment, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InComment[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_iseqC, '-', A_NEXT, TPS_InCloseCommentFirst, 0, NULL},
    {NULL, 0, A_NEXT, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InCloseCommentFirst[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_iseqC, '-', A_NEXT, TPS_InCloseCommentLast, 0, NULL},
    {NULL, 0, A_NEXT, TPS_InComment, 0, NULL}
};

static const TParserStateActionItem actionTPS_InCloseCommentLast[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_iseqC, '-', A_NEXT, TPS_Null, 0, NULL},
    {p_iseqC, '>', A_NEXT, TPS_InCommentEnd, 0, NULL},
    {NULL, 0, A_NEXT, TPS_InComment, 0, NULL}
};

static const TParserStateActionItem actionTPS_InCommentEnd[] = {
    {NULL, 0, A_BINGO | A_CLRALL, TPS_Base, TAG_T, NULL}
};

static const TParserStateActionItem actionTPS_InHostFirstDomain[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isasclet, 0, A_NEXT, TPS_InHostDomainSecond, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InHost, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InHostDomainSecond[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isasclet, 0, A_NEXT, TPS_InHostDomain, 0, NULL},
    {p_isdigit, 0, A_PUSH, TPS_InHost, 0, NULL},
    {p_iseqC, '-', A_PUSH, TPS_InHostFirstAN, 0, NULL},
    {p_iseqC, '_', A_PUSH, TPS_InHostFirstAN, 0, NULL},
    {p_iseqC, '.', A_PUSH, TPS_InHostFirstDomain, 0, NULL},
    {p_iseqC, '@', A_PUSH, TPS_InEmail, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InHostDomain[] = {
    {p_isEOF, 0, A_BINGO | A_CLRALL, TPS_Base, HOST, NULL},
    {p_isasclet, 0, A_NEXT, TPS_InHostDomain, 0, NULL},
    {p_isdigit, 0, A_PUSH, TPS_InHost, 0, NULL},
    {p_iseqC, ':', A_PUSH, TPS_InPortFirst, 0, NULL},
    {p_iseqC, '-', A_PUSH, TPS_InHostFirstAN, 0, NULL},
    {p_iseqC, '_', A_PUSH, TPS_InHostFirstAN, 0, NULL},
    {p_iseqC, '.', A_PUSH, TPS_InHostFirstDomain, 0, NULL},
    {p_iseqC, '@', A_PUSH, TPS_InEmail, 0, NULL},
    {p_isdigit, 0, A_POP, TPS_Null, 0, NULL},
    {p_isstophost, 0, A_BINGO | A_CLRALL, TPS_InURLPathStart, HOST, NULL},
    {p_iseqC, '/', A_PUSH, TPS_InFURL, 0, NULL},
    {NULL, 0, A_BINGO | A_CLRALL, TPS_Base, HOST, NULL}
};

static const TParserStateActionItem actionTPS_InPortFirst[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InPort, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InPort[] = {
    {p_isEOF, 0, A_BINGO | A_CLRALL, TPS_Base, HOST, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InPort, 0, NULL},
    {p_isstophost, 0, A_BINGO | A_CLRALL, TPS_InURLPathStart, HOST, NULL},
    {p_iseqC, '/', A_PUSH, TPS_InFURL, 0, NULL},
    {NULL, 0, A_BINGO | A_CLRALL, TPS_Base, HOST, NULL}
};

static const TParserStateActionItem actionTPS_InHostFirstAN[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InHost, 0, NULL},
    {p_isasclet, 0, A_NEXT, TPS_InHost, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InHost[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InHost, 0, NULL},
    {p_isasclet, 0, A_NEXT, TPS_InHost, 0, NULL},
    {p_iseqC, '@', A_PUSH, TPS_InEmail, 0, NULL},
    {p_iseqC, '.', A_PUSH, TPS_InHostFirstDomain, 0, NULL},
    {p_iseqC, '-', A_PUSH, TPS_InHostFirstAN, 0, NULL},
    {p_iseqC, '_', A_PUSH, TPS_InHostFirstAN, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InEmail[] = {
    {p_isstophost, 0, A_POP, TPS_Null, 0, NULL},
    {p_ishost, 0, A_BINGO | A_CLRALL, TPS_Base, EMAIL, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InFileFirst[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isasclet, 0, A_NEXT, TPS_InFile, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InFile, 0, NULL},
    {p_iseqC, '.', A_NEXT, TPS_InPathFirst, 0, NULL},
    {p_iseqC, '_', A_NEXT, TPS_InFile, 0, NULL},
    {p_iseqC, '~', A_PUSH, TPS_InFileTwiddle, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InFileTwiddle[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isasclet, 0, A_NEXT, TPS_InFile, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InFile, 0, NULL},
    {p_iseqC, '_', A_NEXT, TPS_InFile, 0, NULL},
    {p_iseqC, '/', A_NEXT, TPS_InFileFirst, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InPathFirst[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isasclet, 0, A_NEXT, TPS_InFile, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InFile, 0, NULL},
    {p_iseqC, '_', A_NEXT, TPS_InFile, 0, NULL},
    {p_iseqC, '.', A_NEXT, TPS_InPathSecond, 0, NULL},
    {p_iseqC, '/', A_NEXT, TPS_InFileFirst, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InPathFirstFirst[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_iseqC, '.', A_NEXT, TPS_InPathSecond, 0, NULL},
    {p_iseqC, '/', A_NEXT, TPS_InFileFirst, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InPathSecond[] = {
    {p_isEOF, 0, A_BINGO | A_CLEAR, TPS_Base, FILEPATH, NULL},
    {p_iseqC, '/', A_NEXT | A_PUSH, TPS_InFileFirst, 0, NULL},
    {p_iseqC, '/', A_BINGO | A_CLEAR, TPS_Base, FILEPATH, NULL},
    {p_isspace, 0, A_BINGO | A_CLEAR, TPS_Base, FILEPATH, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InFile[] = {
    {p_isEOF, 0, A_BINGO, TPS_Base, FILEPATH, NULL},
    {p_isasclet, 0, A_NEXT, TPS_InFile, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InFile, 0, NULL},
    {p_iseqC, '.', A_PUSH, TPS_InFileNext, 0, NULL},
    {p_iseqC, '_', A_NEXT, TPS_InFile, 0, NULL},
    {p_iseqC, '-', A_NEXT, TPS_InFile, 0, NULL},
    {p_iseqC, '/', A_PUSH, TPS_InFileFirst, 0, NULL},
    {NULL, 0, A_BINGO, TPS_Base, FILEPATH, NULL}
};

static const TParserStateActionItem actionTPS_InFileNext[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isasclet, 0, A_CLEAR, TPS_InFile, 0, NULL},
    {p_isdigit, 0, A_CLEAR, TPS_InFile, 0, NULL},
    {p_iseqC, '_', A_CLEAR, TPS_InFile, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InURLPathFirst[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isurlchar, 0, A_NEXT, TPS_InURLPath, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL},
};

static const TParserStateActionItem actionTPS_InURLPathStart[] = {
    {NULL, 0, A_NEXT, TPS_InURLPath, 0, NULL}
};

static const TParserStateActionItem actionTPS_InURLPath[] = {
    {p_isEOF, 0, A_BINGO, TPS_Base, URLPATH, NULL},
    {p_isurlchar, 0, A_NEXT, TPS_InURLPath, 0, NULL},
    {NULL, 0, A_BINGO, TPS_Base, URLPATH, NULL}
};

static const TParserStateActionItem actionTPS_InFURL[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isURLPath, 0, A_BINGO | A_CLRALL, TPS_Base, URL_T, SpecialFURL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InProtocolFirst[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_iseqC, '/', A_NEXT, TPS_InProtocolSecond, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InProtocolSecond[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_iseqC, '/', A_NEXT, TPS_InProtocolEnd, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InProtocolEnd[] = {
    {NULL, 0, A_BINGO | A_CLRALL, TPS_Base, PROTOCOL, NULL}
};

static const TParserStateActionItem actionTPS_InHyphenAsciiWordFirst[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isasclet, 0, A_NEXT, TPS_InHyphenAsciiWord, 0, NULL},
    {p_isalpha, 0, A_NEXT, TPS_InHyphenWord, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InHyphenDigitLookahead, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InHyphenAsciiWord[] = {
    {p_isEOF, 0, A_BINGO | A_CLRALL, TPS_InParseHyphen, ASCIIHWORD, SpecialHyphen},
    {p_isasclet, 0, A_NEXT, TPS_InHyphenAsciiWord, 0, NULL},
    {p_isalpha, 0, A_NEXT, TPS_InHyphenWord, 0, NULL},
    {p_isspecial, 0, A_NEXT, TPS_InHyphenWord, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InHyphenNumWord, 0, NULL},
    {p_iseqC, '-', A_PUSH, TPS_InHyphenAsciiWordFirst, 0, NULL},
    {NULL, 0, A_BINGO | A_CLRALL, TPS_InParseHyphen, ASCIIHWORD, SpecialHyphen}
};

static const TParserStateActionItem actionTPS_InHyphenWordFirst[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isalpha, 0, A_NEXT, TPS_InHyphenWord, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InHyphenDigitLookahead, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InHyphenWord[] = {
    {p_isEOF, 0, A_BINGO | A_CLRALL, TPS_InParseHyphen, HWORD, SpecialHyphen},
    {p_isalpha, 0, A_NEXT, TPS_InHyphenWord, 0, NULL},
    {p_isspecial, 0, A_NEXT, TPS_InHyphenWord, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InHyphenNumWord, 0, NULL},
    {p_iseqC, '-', A_PUSH, TPS_InHyphenWordFirst, 0, NULL},
    {NULL, 0, A_BINGO | A_CLRALL, TPS_InParseHyphen, HWORD, SpecialHyphen}
};

static const TParserStateActionItem actionTPS_InHyphenNumWordFirst[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isalpha, 0, A_NEXT, TPS_InHyphenNumWord, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InHyphenDigitLookahead, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InHyphenNumWord[] = {
    {p_isEOF, 0, A_BINGO | A_CLRALL, TPS_InParseHyphen, NUMHWORD, SpecialHyphen},
    {p_isalnum, 0, A_NEXT, TPS_InHyphenNumWord, 0, NULL},
    {p_isspecial, 0, A_NEXT, TPS_InHyphenNumWord, 0, NULL},
    {p_iseqC, '-', A_PUSH, TPS_InHyphenNumWordFirst, 0, NULL},
    {NULL, 0, A_BINGO | A_CLRALL, TPS_InParseHyphen, NUMHWORD, SpecialHyphen}
};

static const TParserStateActionItem actionTPS_InHyphenDigitLookahead[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InHyphenDigitLookahead, 0, NULL},
    {p_isalpha, 0, A_NEXT, TPS_InHyphenNumWord, 0, NULL},
    {p_isspecial, 0, A_NEXT, TPS_InHyphenNumWord, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InParseHyphen[] = {
    {p_isEOF, 0, A_RERUN, TPS_Base, 0, NULL},
    {p_isasclet, 0, A_NEXT, TPS_InHyphenAsciiWordPart, 0, NULL},
    {p_isalpha, 0, A_NEXT, TPS_InHyphenWordPart, 0, NULL},
    {p_isdigit, 0, A_PUSH, TPS_InHyphenUnsignedInt, 0, NULL},
    {p_iseqC, '-', A_PUSH, TPS_InParseHyphenHyphen, 0, NULL},
    {NULL, 0, A_RERUN, TPS_Base, 0, NULL}
};

static const TParserStateActionItem actionTPS_InParseHyphenHyphen[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isalnum, 0, A_BINGO | A_CLEAR, TPS_InParseHyphen, SPACE, NULL},
    {p_isspecial, 0, A_BINGO | A_CLEAR, TPS_InParseHyphen, SPACE, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};

static const TParserStateActionItem actionTPS_InHyphenWordPart[] = {
    {p_isEOF, 0, A_BINGO, TPS_Base, PARTHWORD, NULL},
    {p_isalpha, 0, A_NEXT, TPS_InHyphenWordPart, 0, NULL},
    {p_isspecial, 0, A_NEXT, TPS_InHyphenWordPart, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InHyphenNumWordPart, 0, NULL},
    {NULL, 0, A_BINGO, TPS_InParseHyphen, PARTHWORD, NULL}
};

static const TParserStateActionItem actionTPS_InHyphenAsciiWordPart[] = {
    {p_isEOF, 0, A_BINGO, TPS_Base, ASCIIPARTHWORD, NULL},
    {p_isasclet, 0, A_NEXT, TPS_InHyphenAsciiWordPart, 0, NULL},
    {p_isalpha, 0, A_NEXT, TPS_InHyphenWordPart, 0, NULL},
    {p_isspecial, 0, A_NEXT, TPS_InHyphenWordPart, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_InHyphenNumWordPart, 0, NULL},
    {NULL, 0, A_BINGO, TPS_InParseHyphen, ASCIIPARTHWORD, NULL}
};

static const TParserStateActionItem actionTPS_InHyphenNumWordPart[] = {
    {p_isEOF, 0, A_BINGO, TPS_Base, NUMPARTHWORD, NULL},
    {p_isalnum, 0, A_NEXT, TPS_InHyphenNumWordPart, 0, NULL},
    {p_isspecial, 0, A_NEXT, TPS_InHyphenNumWordPart, 0, NULL},
    {NULL, 0, A_BINGO, TPS_InParseHyphen, NUMPARTHWORD, NULL}
};

static const TParserStateActionItem actionTPS_InHyphenUnsignedInt[] = {
    {p_isEOF, 0, A_POP, TPS_Null, 0, NULL},
    {p_isdigit, 0, A_NEXT, TPS_Null, 0, NULL},
    {p_isalpha, 0, A_CLEAR, TPS_InHyphenNumWordPart, 0, NULL},
    {p_isspecial, 0, A_CLEAR, TPS_InHyphenNumWordPart, 0, NULL},
    {NULL, 0, A_POP, TPS_Null, 0, NULL}
};


/*
 * main table of per-state parser actions
 */

/* In the order of TParserState. */
static const TParserStateActionItem *const Actions[] = {
    actionTPS_Base, actionTPS_InNumWord, actionTPS_InAsciiWord, actionTPS_InWord, actionTPS_InUnsignedInt,
    actionTPS_InSignedIntFirst, actionTPS_InSignedInt, actionTPS_InSpace, actionTPS_InUDecimalFirst,
    actionTPS_InUDecimal, actionTPS_InDecimalFirst, actionTPS_InDecimal, actionTPS_InVerVersion,
    actionTPS_InSVerVersion, actionTPS_InVersionFirst, actionTPS_InVersion, actionTPS_InMantissaFirst,
    actionTPS_InMantissaSign, actionTPS_InMantissa, actionTPS_InXMLEntityFirst, actionTPS_InXMLEntity,
    actionTPS_InXMLEntityNumFirst, actionTPS_InXMLEntityNum, actionTPS_InXMLEntityHexNumFirst,
    actionTPS_InXMLEntityHexNum, actionTPS_InXMLEntityEnd, actionTPS_InTagFirst, actionTPS_InXMLBegin,
    actionTPS_InTagCloseFirst, actionTPS_InTagName, actionTPS_InTagBeginEnd, actionTPS_InTag,
    actionTPS_InTagEscapeK, actionTPS_InTagEscapeKK, actionTPS_InTagBackSleshed, actionTPS_InTagEnd,
    actionTPS_InCommentFirst, actionTPS_InCommentLast, actionTPS_InComment, actionTPS_InCloseCommentFirst,
    actionTPS_InCloseCommentLast, actionTPS_InCommentEnd, actionTPS_InHostFirstDomain,
    actionTPS_InHostDomainSecond, actionTPS_InHostDomain, actionTPS_InPortFirst, actionTPS_InPort,
    actionTPS_InHostFirstAN, actionTPS_InHost, actionTPS_InEmail, actionTPS_InFileFirst, actionTPS_InFileTwiddle,
    actionTPS_InPathFirst, actionTPS_InPathFirstFirst, actionTPS_InPathSecond, actionTPS_InFile,
    actionTPS_InFileNext, actionTPS_InURLPathFirst, actionTPS_InURLPathStart, actionTPS_InURLPath,
    actionTPS_InFURL, actionTPS_InProtocolFirst, actionTPS_InProtocolSecond, actionTPS_InProtocolEnd,
    actionTPS_InHyphenAsciiWordFirst, actionTPS_InHyphenAsciiWord, actionTPS_InHyphenWordFirst,
    actionTPS_InHyphenWord, actionTPS_InHyphenNumWordFirst, actionTPS_InHyphenNumWord,
    actionTPS_InHyphenDigitLookahead, actionTPS_InParseHyphen, actionTPS_InParseHyphenHyphen,
    actionTPS_InHyphenWordPart, actionTPS_InHyphenAsciiWordPart, actionTPS_InHyphenNumWordPart,
    actionTPS_InHyphenUnsignedInt
};

/* The bytes of the UTF-8 character at s, as pg_utf_mblen counts them. */
static long char_bytes(const unsigned char *s, long left)
{
    long n;
    n = (*s & 0x80) == 0 ? 1 : (*s & 0xe0) == 0xc0 ? 2 : (*s & 0xf0) == 0xe0 ? 3 : (*s & 0xf8) == 0xf0 ? 4 : 1;
    return n < left ? n : left;
}

/* TParserGet: the next token, 1 when there is one. */
static int TParserGet(TParser *prs)
{
    const TParserStateActionItem *item;
    TParserPosition *ptr;
    item = NULL;
    if (prs->state->posbyte >= prs->lenstr) return 0;
    prs->token = prs->str + prs->state->posbyte;
    prs->state->pushedAtAction = NULL;
    while (prs->state->posbyte <= prs->lenstr) {
        if (prs->pool->failed) return 0;
        prs->state->charlen = prs->state->posbyte == prs->lenstr ? 0 :
            char_bytes((const unsigned char *)prs->str + prs->state->posbyte, prs->lenstr - prs->state->posbyte);
        if (prs->state->pushedAtAction) {
            /* After a POP, pick up at the next test. */
            item = prs->state->pushedAtAction + 1;
            prs->state->pushedAtAction = NULL;
        } else item = Actions[prs->state->state];
        while (item->isclass) {
            prs->c = item->c;
            if (item->isclass(prs) != 0) break;
            item++;
        }
        if (item->special) item->special(prs);
        if (item->flags & A_BINGO) {
            prs->lenbytetoken = prs->state->lenbytetoken;
            prs->lenchartoken = prs->state->lenchartoken;
            prs->state->lenbytetoken = prs->state->lenchartoken = 0;
            prs->type = item->type;
        }
        if (item->flags & A_POP) {
            ptr = prs->state->prev;
            freeTParserPosition(prs->pool, prs->state);
            prs->state = ptr;
        } else if (item->flags & A_PUSH) {
            prs->state->pushedAtAction = item;
            ptr = newTParserPosition(prs->pool, prs->state);
            if (!ptr) return 0;
            prs->state = ptr;
        } else if (item->flags & A_CLEAR) {
            ptr = prs->state->prev->prev;
            freeTParserPosition(prs->pool, prs->state->prev);
            prs->state->prev = ptr;
        } else if (item->flags & A_CLRALL) {
            while (prs->state->prev) {
                ptr = prs->state->prev->prev;
                freeTParserPosition(prs->pool, prs->state->prev);
                prs->state->prev = ptr;
            }
        } else if (item->flags & A_MERGE) {
            ptr = prs->state;
            prs->state = prs->state->prev;
            prs->state->posbyte = ptr->posbyte;
            prs->state->poschar = ptr->poschar;
            prs->state->charlen = ptr->charlen;
            prs->state->lenbytetoken = ptr->lenbytetoken;
            prs->state->lenchartoken = ptr->lenchartoken;
            freeTParserPosition(prs->pool, ptr);
        }
        if (item->tostate != TPS_Null) prs->state->state = item->tostate;
        if ((item->flags & A_BINGO) || (prs->state->posbyte >= prs->lenstr && (item->flags & A_RERUN) == 0)) break;
        if (item->flags & (A_RERUN | A_POP)) continue;
        if (prs->state->charlen) {
            prs->state->posbyte += prs->state->charlen;
            prs->state->lenbytetoken += prs->state->charlen;
            prs->state->poschar++;
            prs->state->lenchartoken++;
        }
    }
    return item && (item->flags & A_BINGO);
}

/* ---- entry points ------------------------------------------------------ */

int db_ts_space(unsigned long c)
{
    return iswspace_c(c);
}

int db_ts_alnum(unsigned long c)
{
    return iswalpha_c(c) || iswdigit_c(c);
}

struct db_ts_parser {
    TParserPool pool;
    TParser prs;
};

db_ts_parser_t *db_ts_parser_new(const char *text, size_t size, db_ts_alloc_fn alloc, void *user)
{
    db_ts_parser_t *p;
    unsigned long *w;
    long i, n, len;
    p = (db_ts_parser_t *)alloc(user, sizeof(*p));
    if (!p) return NULL;
    memset(p, 0, sizeof(*p));
    p->pool.alloc = alloc;
    p->pool.user = user;
    w = (unsigned long *)alloc(user, (size + 1) * sizeof(unsigned long));
    if (!w) return NULL;
    for (i = n = 0; i < (long)size; i += len) {
        len = char_bytes((const unsigned char *)text + i, (long)size - i);
        w[n++] = len == char_bytes((const unsigned char *)text + i, 4) ? utf8_char((const unsigned char *)text + i) :
                 (unsigned char)text[i];
    }
    w[n] = 0;
    p->prs.str = text;
    p->prs.lenstr = (long)size;
    p->prs.wstr = w;
    p->prs.pool = &p->pool;
    p->prs.state = newTParserPosition(&p->pool, NULL);
    if (!p->prs.state) return NULL;
    p->prs.state->state = TPS_Base;
    return p;
}

int db_ts_parser_next(db_ts_parser_t *p, const char **token, size_t *size)
{
    if (!TParserGet(&p->prs)) return p->pool.failed ? -1 : 0;
    *token = p->prs.token;
    *size = (size_t)p->prs.lenbytetoken;
    return p->prs.type;
}
