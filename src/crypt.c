/* pgcrypto's crypt() and gen_salt(), built in: bcrypt ($2a$, $2b$, $2y$,
 * and $2x$ with its old sign-extension bug), md5crypt ($1$) and
 * PostgreSQL 18's sha256crypt and sha512crypt ($5$, $6$), each as its
 * reference makes it (OpenBSD's and Openwall's bcrypt, $2a$'s safety
 * measure included; Poul-Henning Kamp's md5crypt; Ulrich Drepper's
 * SHA-crypt), so a hash made by libc's crypt(), pgcrypto or a library
 * checks here and the other way. The DES-based ones (2 characters, or _)
 * are not here. */
#include "internal.h"
#include "cipher.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W32(x) ((x) & 0xFFFFFFFFUL)

/* Blowfish's initial state: the fraction of pi in hexadecimal, its first
 * 18 words P, the next 1024 the four S-boxes. */
static const unsigned long bf_init_p[18] = {
    0x243f6a88UL, 0x85a308d3UL, 0x13198a2eUL, 0x03707344UL, 0xa4093822UL, 0x299f31d0UL, 0x082efa98UL,
    0xec4e6c89UL, 0x452821e6UL, 0x38d01377UL, 0xbe5466cfUL, 0x34e90c6cUL, 0xc0ac29b7UL, 0xc97c50ddUL,
    0x3f84d5b5UL, 0xb5470917UL, 0x9216d5d9UL, 0x8979fb1bUL
};

static const unsigned long bf_init_s[4][256] = {
    {
        0xd1310ba6UL, 0x98dfb5acUL, 0x2ffd72dbUL, 0xd01adfb7UL, 0xb8e1afedUL, 0x6a267e96UL, 0xba7c9045UL,
        0xf12c7f99UL, 0x24a19947UL, 0xb3916cf7UL, 0x0801f2e2UL, 0x858efc16UL, 0x636920d8UL, 0x71574e69UL,
        0xa458fea3UL, 0xf4933d7eUL, 0x0d95748fUL, 0x728eb658UL, 0x718bcd58UL, 0x82154aeeUL, 0x7b54a41dUL,
        0xc25a59b5UL, 0x9c30d539UL, 0x2af26013UL, 0xc5d1b023UL, 0x286085f0UL, 0xca417918UL, 0xb8db38efUL,
        0x8e79dcb0UL, 0x603a180eUL, 0x6c9e0e8bUL, 0xb01e8a3eUL, 0xd71577c1UL, 0xbd314b27UL, 0x78af2fdaUL,
        0x55605c60UL, 0xe65525f3UL, 0xaa55ab94UL, 0x57489862UL, 0x63e81440UL, 0x55ca396aUL, 0x2aab10b6UL,
        0xb4cc5c34UL, 0x1141e8ceUL, 0xa15486afUL, 0x7c72e993UL, 0xb3ee1411UL, 0x636fbc2aUL, 0x2ba9c55dUL,
        0x741831f6UL, 0xce5c3e16UL, 0x9b87931eUL, 0xafd6ba33UL, 0x6c24cf5cUL, 0x7a325381UL, 0x28958677UL,
        0x3b8f4898UL, 0x6b4bb9afUL, 0xc4bfe81bUL, 0x66282193UL, 0x61d809ccUL, 0xfb21a991UL, 0x487cac60UL,
        0x5dec8032UL, 0xef845d5dUL, 0xe98575b1UL, 0xdc262302UL, 0xeb651b88UL, 0x23893e81UL, 0xd396acc5UL,
        0x0f6d6ff3UL, 0x83f44239UL, 0x2e0b4482UL, 0xa4842004UL, 0x69c8f04aUL, 0x9e1f9b5eUL, 0x21c66842UL,
        0xf6e96c9aUL, 0x670c9c61UL, 0xabd388f0UL, 0x6a51a0d2UL, 0xd8542f68UL, 0x960fa728UL, 0xab5133a3UL,
        0x6eef0b6cUL, 0x137a3be4UL, 0xba3bf050UL, 0x7efb2a98UL, 0xa1f1651dUL, 0x39af0176UL, 0x66ca593eUL,
        0x82430e88UL, 0x8cee8619UL, 0x456f9fb4UL, 0x7d84a5c3UL, 0x3b8b5ebeUL, 0xe06f75d8UL, 0x85c12073UL,
        0x401a449fUL, 0x56c16aa6UL, 0x4ed3aa62UL, 0x363f7706UL, 0x1bfedf72UL, 0x429b023dUL, 0x37d0d724UL,
        0xd00a1248UL, 0xdb0fead3UL, 0x49f1c09bUL, 0x075372c9UL, 0x80991b7bUL, 0x25d479d8UL, 0xf6e8def7UL,
        0xe3fe501aUL, 0xb6794c3bUL, 0x976ce0bdUL, 0x04c006baUL, 0xc1a94fb6UL, 0x409f60c4UL, 0x5e5c9ec2UL,
        0x196a2463UL, 0x68fb6fafUL, 0x3e6c53b5UL, 0x1339b2ebUL, 0x3b52ec6fUL, 0x6dfc511fUL, 0x9b30952cUL,
        0xcc814544UL, 0xaf5ebd09UL, 0xbee3d004UL, 0xde334afdUL, 0x660f2807UL, 0x192e4bb3UL, 0xc0cba857UL,
        0x45c8740fUL, 0xd20b5f39UL, 0xb9d3fbdbUL, 0x5579c0bdUL, 0x1a60320aUL, 0xd6a100c6UL, 0x402c7279UL,
        0x679f25feUL, 0xfb1fa3ccUL, 0x8ea5e9f8UL, 0xdb3222f8UL, 0x3c7516dfUL, 0xfd616b15UL, 0x2f501ec8UL,
        0xad0552abUL, 0x323db5faUL, 0xfd238760UL, 0x53317b48UL, 0x3e00df82UL, 0x9e5c57bbUL, 0xca6f8ca0UL,
        0x1a87562eUL, 0xdf1769dbUL, 0xd542a8f6UL, 0x287effc3UL, 0xac6732c6UL, 0x8c4f5573UL, 0x695b27b0UL,
        0xbbca58c8UL, 0xe1ffa35dUL, 0xb8f011a0UL, 0x10fa3d98UL, 0xfd2183b8UL, 0x4afcb56cUL, 0x2dd1d35bUL,
        0x9a53e479UL, 0xb6f84565UL, 0xd28e49bcUL, 0x4bfb9790UL, 0xe1ddf2daUL, 0xa4cb7e33UL, 0x62fb1341UL,
        0xcee4c6e8UL, 0xef20cadaUL, 0x36774c01UL, 0xd07e9efeUL, 0x2bf11fb4UL, 0x95dbda4dUL, 0xae909198UL,
        0xeaad8e71UL, 0x6b93d5a0UL, 0xd08ed1d0UL, 0xafc725e0UL, 0x8e3c5b2fUL, 0x8e7594b7UL, 0x8ff6e2fbUL,
        0xf2122b64UL, 0x8888b812UL, 0x900df01cUL, 0x4fad5ea0UL, 0x688fc31cUL, 0xd1cff191UL, 0xb3a8c1adUL,
        0x2f2f2218UL, 0xbe0e1777UL, 0xea752dfeUL, 0x8b021fa1UL, 0xe5a0cc0fUL, 0xb56f74e8UL, 0x18acf3d6UL,
        0xce89e299UL, 0xb4a84fe0UL, 0xfd13e0b7UL, 0x7cc43b81UL, 0xd2ada8d9UL, 0x165fa266UL, 0x80957705UL,
        0x93cc7314UL, 0x211a1477UL, 0xe6ad2065UL, 0x77b5fa86UL, 0xc75442f5UL, 0xfb9d35cfUL, 0xebcdaf0cUL,
        0x7b3e89a0UL, 0xd6411bd3UL, 0xae1e7e49UL, 0x00250e2dUL, 0x2071b35eUL, 0x226800bbUL, 0x57b8e0afUL,
        0x2464369bUL, 0xf009b91eUL, 0x5563911dUL, 0x59dfa6aaUL, 0x78c14389UL, 0xd95a537fUL, 0x207d5ba2UL,
        0x02e5b9c5UL, 0x83260376UL, 0x6295cfa9UL, 0x11c81968UL, 0x4e734a41UL, 0xb3472dcaUL, 0x7b14a94aUL,
        0x1b510052UL, 0x9a532915UL, 0xd60f573fUL, 0xbc9bc6e4UL, 0x2b60a476UL, 0x81e67400UL, 0x08ba6fb5UL,
        0x571be91fUL, 0xf296ec6bUL, 0x2a0dd915UL, 0xb6636521UL, 0xe7b9f9b6UL, 0xff34052eUL, 0xc5855664UL,
        0x53b02d5dUL, 0xa99f8fa1UL, 0x08ba4799UL, 0x6e85076aUL
    },
    {
        0x4b7a70e9UL, 0xb5b32944UL, 0xdb75092eUL, 0xc4192623UL, 0xad6ea6b0UL, 0x49a7df7dUL, 0x9cee60b8UL,
        0x8fedb266UL, 0xecaa8c71UL, 0x699a17ffUL, 0x5664526cUL, 0xc2b19ee1UL, 0x193602a5UL, 0x75094c29UL,
        0xa0591340UL, 0xe4183a3eUL, 0x3f54989aUL, 0x5b429d65UL, 0x6b8fe4d6UL, 0x99f73fd6UL, 0xa1d29c07UL,
        0xefe830f5UL, 0x4d2d38e6UL, 0xf0255dc1UL, 0x4cdd2086UL, 0x8470eb26UL, 0x6382e9c6UL, 0x021ecc5eUL,
        0x09686b3fUL, 0x3ebaefc9UL, 0x3c971814UL, 0x6b6a70a1UL, 0x687f3584UL, 0x52a0e286UL, 0xb79c5305UL,
        0xaa500737UL, 0x3e07841cUL, 0x7fdeae5cUL, 0x8e7d44ecUL, 0x5716f2b8UL, 0xb03ada37UL, 0xf0500c0dUL,
        0xf01c1f04UL, 0x0200b3ffUL, 0xae0cf51aUL, 0x3cb574b2UL, 0x25837a58UL, 0xdc0921bdUL, 0xd19113f9UL,
        0x7ca92ff6UL, 0x94324773UL, 0x22f54701UL, 0x3ae5e581UL, 0x37c2dadcUL, 0xc8b57634UL, 0x9af3dda7UL,
        0xa9446146UL, 0x0fd0030eUL, 0xecc8c73eUL, 0xa4751e41UL, 0xe238cd99UL, 0x3bea0e2fUL, 0x3280bba1UL,
        0x183eb331UL, 0x4e548b38UL, 0x4f6db908UL, 0x6f420d03UL, 0xf60a04bfUL, 0x2cb81290UL, 0x24977c79UL,
        0x5679b072UL, 0xbcaf89afUL, 0xde9a771fUL, 0xd9930810UL, 0xb38bae12UL, 0xdccf3f2eUL, 0x5512721fUL,
        0x2e6b7124UL, 0x501adde6UL, 0x9f84cd87UL, 0x7a584718UL, 0x7408da17UL, 0xbc9f9abcUL, 0xe94b7d8cUL,
        0xec7aec3aUL, 0xdb851dfaUL, 0x63094366UL, 0xc464c3d2UL, 0xef1c1847UL, 0x3215d908UL, 0xdd433b37UL,
        0x24c2ba16UL, 0x12a14d43UL, 0x2a65c451UL, 0x50940002UL, 0x133ae4ddUL, 0x71dff89eUL, 0x10314e55UL,
        0x81ac77d6UL, 0x5f11199bUL, 0x043556f1UL, 0xd7a3c76bUL, 0x3c11183bUL, 0x5924a509UL, 0xf28fe6edUL,
        0x97f1fbfaUL, 0x9ebabf2cUL, 0x1e153c6eUL, 0x86e34570UL, 0xeae96fb1UL, 0x860e5e0aUL, 0x5a3e2ab3UL,
        0x771fe71cUL, 0x4e3d06faUL, 0x2965dcb9UL, 0x99e71d0fUL, 0x803e89d6UL, 0x5266c825UL, 0x2e4cc978UL,
        0x9c10b36aUL, 0xc6150ebaUL, 0x94e2ea78UL, 0xa5fc3c53UL, 0x1e0a2df4UL, 0xf2f74ea7UL, 0x361d2b3dUL,
        0x1939260fUL, 0x19c27960UL, 0x5223a708UL, 0xf71312b6UL, 0xebadfe6eUL, 0xeac31f66UL, 0xe3bc4595UL,
        0xa67bc883UL, 0xb17f37d1UL, 0x018cff28UL, 0xc332ddefUL, 0xbe6c5aa5UL, 0x65582185UL, 0x68ab9802UL,
        0xeecea50fUL, 0xdb2f953bUL, 0x2aef7dadUL, 0x5b6e2f84UL, 0x1521b628UL, 0x29076170UL, 0xecdd4775UL,
        0x619f1510UL, 0x13cca830UL, 0xeb61bd96UL, 0x0334fe1eUL, 0xaa0363cfUL, 0xb5735c90UL, 0x4c70a239UL,
        0xd59e9e0bUL, 0xcbaade14UL, 0xeecc86bcUL, 0x60622ca7UL, 0x9cab5cabUL, 0xb2f3846eUL, 0x648b1eafUL,
        0x19bdf0caUL, 0xa02369b9UL, 0x655abb50UL, 0x40685a32UL, 0x3c2ab4b3UL, 0x319ee9d5UL, 0xc021b8f7UL,
        0x9b540b19UL, 0x875fa099UL, 0x95f7997eUL, 0x623d7da8UL, 0xf837889aUL, 0x97e32d77UL, 0x11ed935fUL,
        0x16681281UL, 0x0e358829UL, 0xc7e61fd6UL, 0x96dedfa1UL, 0x7858ba99UL, 0x57f584a5UL, 0x1b227263UL,
        0x9b83c3ffUL, 0x1ac24696UL, 0xcdb30aebUL, 0x532e3054UL, 0x8fd948e4UL, 0x6dbc3128UL, 0x58ebf2efUL,
        0x34c6ffeaUL, 0xfe28ed61UL, 0xee7c3c73UL, 0x5d4a14d9UL, 0xe864b7e3UL, 0x42105d14UL, 0x203e13e0UL,
        0x45eee2b6UL, 0xa3aaabeaUL, 0xdb6c4f15UL, 0xfacb4fd0UL, 0xc742f442UL, 0xef6abbb5UL, 0x654f3b1dUL,
        0x41cd2105UL, 0xd81e799eUL, 0x86854dc7UL, 0xe44b476aUL, 0x3d816250UL, 0xcf62a1f2UL, 0x5b8d2646UL,
        0xfc8883a0UL, 0xc1c7b6a3UL, 0x7f1524c3UL, 0x69cb7492UL, 0x47848a0bUL, 0x5692b285UL, 0x095bbf00UL,
        0xad19489dUL, 0x1462b174UL, 0x23820e00UL, 0x58428d2aUL, 0x0c55f5eaUL, 0x1dadf43eUL, 0x233f7061UL,
        0x3372f092UL, 0x8d937e41UL, 0xd65fecf1UL, 0x6c223bdbUL, 0x7cde3759UL, 0xcbee7460UL, 0x4085f2a7UL,
        0xce77326eUL, 0xa6078084UL, 0x19f8509eUL, 0xe8efd855UL, 0x61d99735UL, 0xa969a7aaUL, 0xc50c06c2UL,
        0x5a04abfcUL, 0x800bcadcUL, 0x9e447a2eUL, 0xc3453484UL, 0xfdd56705UL, 0x0e1e9ec9UL, 0xdb73dbd3UL,
        0x105588cdUL, 0x675fda79UL, 0xe3674340UL, 0xc5c43465UL, 0x713e38d8UL, 0x3d28f89eUL, 0xf16dff20UL,
        0x153e21e7UL, 0x8fb03d4aUL, 0xe6e39f2bUL, 0xdb83adf7UL
    },
    {
        0xe93d5a68UL, 0x948140f7UL, 0xf64c261cUL, 0x94692934UL, 0x411520f7UL, 0x7602d4f7UL, 0xbcf46b2eUL,
        0xd4a20068UL, 0xd4082471UL, 0x3320f46aUL, 0x43b7d4b7UL, 0x500061afUL, 0x1e39f62eUL, 0x97244546UL,
        0x14214f74UL, 0xbf8b8840UL, 0x4d95fc1dUL, 0x96b591afUL, 0x70f4ddd3UL, 0x66a02f45UL, 0xbfbc09ecUL,
        0x03bd9785UL, 0x7fac6dd0UL, 0x31cb8504UL, 0x96eb27b3UL, 0x55fd3941UL, 0xda2547e6UL, 0xabca0a9aUL,
        0x28507825UL, 0x530429f4UL, 0x0a2c86daUL, 0xe9b66dfbUL, 0x68dc1462UL, 0xd7486900UL, 0x680ec0a4UL,
        0x27a18deeUL, 0x4f3ffea2UL, 0xe887ad8cUL, 0xb58ce006UL, 0x7af4d6b6UL, 0xaace1e7cUL, 0xd3375fecUL,
        0xce78a399UL, 0x406b2a42UL, 0x20fe9e35UL, 0xd9f385b9UL, 0xee39d7abUL, 0x3b124e8bUL, 0x1dc9faf7UL,
        0x4b6d1856UL, 0x26a36631UL, 0xeae397b2UL, 0x3a6efa74UL, 0xdd5b4332UL, 0x6841e7f7UL, 0xca7820fbUL,
        0xfb0af54eUL, 0xd8feb397UL, 0x454056acUL, 0xba489527UL, 0x55533a3aUL, 0x20838d87UL, 0xfe6ba9b7UL,
        0xd096954bUL, 0x55a867bcUL, 0xa1159a58UL, 0xcca92963UL, 0x99e1db33UL, 0xa62a4a56UL, 0x3f3125f9UL,
        0x5ef47e1cUL, 0x9029317cUL, 0xfdf8e802UL, 0x04272f70UL, 0x80bb155cUL, 0x05282ce3UL, 0x95c11548UL,
        0xe4c66d22UL, 0x48c1133fUL, 0xc70f86dcUL, 0x07f9c9eeUL, 0x41041f0fUL, 0x404779a4UL, 0x5d886e17UL,
        0x325f51ebUL, 0xd59bc0d1UL, 0xf2bcc18fUL, 0x41113564UL, 0x257b7834UL, 0x602a9c60UL, 0xdff8e8a3UL,
        0x1f636c1bUL, 0x0e12b4c2UL, 0x02e1329eUL, 0xaf664fd1UL, 0xcad18115UL, 0x6b2395e0UL, 0x333e92e1UL,
        0x3b240b62UL, 0xeebeb922UL, 0x85b2a20eUL, 0xe6ba0d99UL, 0xde720c8cUL, 0x2da2f728UL, 0xd0127845UL,
        0x95b794fdUL, 0x647d0862UL, 0xe7ccf5f0UL, 0x5449a36fUL, 0x877d48faUL, 0xc39dfd27UL, 0xf33e8d1eUL,
        0x0a476341UL, 0x992eff74UL, 0x3a6f6eabUL, 0xf4f8fd37UL, 0xa812dc60UL, 0xa1ebddf8UL, 0x991be14cUL,
        0xdb6e6b0dUL, 0xc67b5510UL, 0x6d672c37UL, 0x2765d43bUL, 0xdcd0e804UL, 0xf1290dc7UL, 0xcc00ffa3UL,
        0xb5390f92UL, 0x690fed0bUL, 0x667b9ffbUL, 0xcedb7d9cUL, 0xa091cf0bUL, 0xd9155ea3UL, 0xbb132f88UL,
        0x515bad24UL, 0x7b9479bfUL, 0x763bd6ebUL, 0x37392eb3UL, 0xcc115979UL, 0x8026e297UL, 0xf42e312dUL,
        0x6842ada7UL, 0xc66a2b3bUL, 0x12754cccUL, 0x782ef11cUL, 0x6a124237UL, 0xb79251e7UL, 0x06a1bbe6UL,
        0x4bfb6350UL, 0x1a6b1018UL, 0x11caedfaUL, 0x3d25bdd8UL, 0xe2e1c3c9UL, 0x44421659UL, 0x0a121386UL,
        0xd90cec6eUL, 0xd5abea2aUL, 0x64af674eUL, 0xda86a85fUL, 0xbebfe988UL, 0x64e4c3feUL, 0x9dbc8057UL,
        0xf0f7c086UL, 0x60787bf8UL, 0x6003604dUL, 0xd1fd8346UL, 0xf6381fb0UL, 0x7745ae04UL, 0xd736fcccUL,
        0x83426b33UL, 0xf01eab71UL, 0xb0804187UL, 0x3c005e5fUL, 0x77a057beUL, 0xbde8ae24UL, 0x55464299UL,
        0xbf582e61UL, 0x4e58f48fUL, 0xf2ddfda2UL, 0xf474ef38UL, 0x8789bdc2UL, 0x5366f9c3UL, 0xc8b38e74UL,
        0xb475f255UL, 0x46fcd9b9UL, 0x7aeb2661UL, 0x8b1ddf84UL, 0x846a0e79UL, 0x915f95e2UL, 0x466e598eUL,
        0x20b45770UL, 0x8cd55591UL, 0xc902de4cUL, 0xb90bace1UL, 0xbb8205d0UL, 0x11a86248UL, 0x7574a99eUL,
        0xb77f19b6UL, 0xe0a9dc09UL, 0x662d09a1UL, 0xc4324633UL, 0xe85a1f02UL, 0x09f0be8cUL, 0x4a99a025UL,
        0x1d6efe10UL, 0x1ab93d1dUL, 0x0ba5a4dfUL, 0xa186f20fUL, 0x2868f169UL, 0xdcb7da83UL, 0x573906feUL,
        0xa1e2ce9bUL, 0x4fcd7f52UL, 0x50115e01UL, 0xa70683faUL, 0xa002b5c4UL, 0x0de6d027UL, 0x9af88c27UL,
        0x773f8641UL, 0xc3604c06UL, 0x61a806b5UL, 0xf0177a28UL, 0xc0f586e0UL, 0x006058aaUL, 0x30dc7d62UL,
        0x11e69ed7UL, 0x2338ea63UL, 0x53c2dd94UL, 0xc2c21634UL, 0xbbcbee56UL, 0x90bcb6deUL, 0xebfc7da1UL,
        0xce591d76UL, 0x6f05e409UL, 0x4b7c0188UL, 0x39720a3dUL, 0x7c927c24UL, 0x86e3725fUL, 0x724d9db9UL,
        0x1ac15bb4UL, 0xd39eb8fcUL, 0xed545578UL, 0x08fca5b5UL, 0xd83d7cd3UL, 0x4dad0fc4UL, 0x1e50ef5eUL,
        0xb161e6f8UL, 0xa28514d9UL, 0x6c51133cUL, 0x6fd5c7e7UL, 0x56e14ec4UL, 0x362abfceUL, 0xddc6c837UL,
        0xd79a3234UL, 0x92638212UL, 0x670efa8eUL, 0x406000e0UL
    },
    {
        0x3a39ce37UL, 0xd3faf5cfUL, 0xabc27737UL, 0x5ac52d1bUL, 0x5cb0679eUL, 0x4fa33742UL, 0xd3822740UL,
        0x99bc9bbeUL, 0xd5118e9dUL, 0xbf0f7315UL, 0xd62d1c7eUL, 0xc700c47bUL, 0xb78c1b6bUL, 0x21a19045UL,
        0xb26eb1beUL, 0x6a366eb4UL, 0x5748ab2fUL, 0xbc946e79UL, 0xc6a376d2UL, 0x6549c2c8UL, 0x530ff8eeUL,
        0x468dde7dUL, 0xd5730a1dUL, 0x4cd04dc6UL, 0x2939bbdbUL, 0xa9ba4650UL, 0xac9526e8UL, 0xbe5ee304UL,
        0xa1fad5f0UL, 0x6a2d519aUL, 0x63ef8ce2UL, 0x9a86ee22UL, 0xc089c2b8UL, 0x43242ef6UL, 0xa51e03aaUL,
        0x9cf2d0a4UL, 0x83c061baUL, 0x9be96a4dUL, 0x8fe51550UL, 0xba645bd6UL, 0x2826a2f9UL, 0xa73a3ae1UL,
        0x4ba99586UL, 0xef5562e9UL, 0xc72fefd3UL, 0xf752f7daUL, 0x3f046f69UL, 0x77fa0a59UL, 0x80e4a915UL,
        0x87b08601UL, 0x9b09e6adUL, 0x3b3ee593UL, 0xe990fd5aUL, 0x9e34d797UL, 0x2cf0b7d9UL, 0x022b8b51UL,
        0x96d5ac3aUL, 0x017da67dUL, 0xd1cf3ed6UL, 0x7c7d2d28UL, 0x1f9f25cfUL, 0xadf2b89bUL, 0x5ad6b472UL,
        0x5a88f54cUL, 0xe029ac71UL, 0xe019a5e6UL, 0x47b0acfdUL, 0xed93fa9bUL, 0xe8d3c48dUL, 0x283b57ccUL,
        0xf8d56629UL, 0x79132e28UL, 0x785f0191UL, 0xed756055UL, 0xf7960e44UL, 0xe3d35e8cUL, 0x15056dd4UL,
        0x88f46dbaUL, 0x03a16125UL, 0x0564f0bdUL, 0xc3eb9e15UL, 0x3c9057a2UL, 0x97271aecUL, 0xa93a072aUL,
        0x1b3f6d9bUL, 0x1e6321f5UL, 0xf59c66fbUL, 0x26dcf319UL, 0x7533d928UL, 0xb155fdf5UL, 0x03563482UL,
        0x8aba3cbbUL, 0x28517711UL, 0xc20ad9f8UL, 0xabcc5167UL, 0xccad925fUL, 0x4de81751UL, 0x3830dc8eUL,
        0x379d5862UL, 0x9320f991UL, 0xea7a90c2UL, 0xfb3e7bceUL, 0x5121ce64UL, 0x774fbe32UL, 0xa8b6e37eUL,
        0xc3293d46UL, 0x48de5369UL, 0x6413e680UL, 0xa2ae0810UL, 0xdd6db224UL, 0x69852dfdUL, 0x09072166UL,
        0xb39a460aUL, 0x6445c0ddUL, 0x586cdecfUL, 0x1c20c8aeUL, 0x5bbef7ddUL, 0x1b588d40UL, 0xccd2017fUL,
        0x6bb4e3bbUL, 0xdda26a7eUL, 0x3a59ff45UL, 0x3e350a44UL, 0xbcb4cdd5UL, 0x72eacea8UL, 0xfa6484bbUL,
        0x8d6612aeUL, 0xbf3c6f47UL, 0xd29be463UL, 0x542f5d9eUL, 0xaec2771bUL, 0xf64e6370UL, 0x740e0d8dUL,
        0xe75b1357UL, 0xf8721671UL, 0xaf537d5dUL, 0x4040cb08UL, 0x4eb4e2ccUL, 0x34d2466aUL, 0x0115af84UL,
        0xe1b00428UL, 0x95983a1dUL, 0x06b89fb4UL, 0xce6ea048UL, 0x6f3f3b82UL, 0x3520ab82UL, 0x011a1d4bUL,
        0x277227f8UL, 0x611560b1UL, 0xe7933fdcUL, 0xbb3a792bUL, 0x344525bdUL, 0xa08839e1UL, 0x51ce794bUL,
        0x2f32c9b7UL, 0xa01fbac9UL, 0xe01cc87eUL, 0xbcc7d1f6UL, 0xcf0111c3UL, 0xa1e8aac7UL, 0x1a908749UL,
        0xd44fbd9aUL, 0xd0dadecbUL, 0xd50ada38UL, 0x0339c32aUL, 0xc6913667UL, 0x8df9317cUL, 0xe0b12b4fUL,
        0xf79e59b7UL, 0x43f5bb3aUL, 0xf2d519ffUL, 0x27d9459cUL, 0xbf97222cUL, 0x15e6fc2aUL, 0x0f91fc71UL,
        0x9b941525UL, 0xfae59361UL, 0xceb69cebUL, 0xc2a86459UL, 0x12baa8d1UL, 0xb6c1075eUL, 0xe3056a0cUL,
        0x10d25065UL, 0xcb03a442UL, 0xe0ec6e0eUL, 0x1698db3bUL, 0x4c98a0beUL, 0x3278e964UL, 0x9f1f9532UL,
        0xe0d392dfUL, 0xd3a0342bUL, 0x8971f21eUL, 0x1b0a7441UL, 0x4ba3348cUL, 0xc5be7120UL, 0xc37632d8UL,
        0xdf359f8dUL, 0x9b992f2eUL, 0xe60b6f47UL, 0x0fe3f11dUL, 0xe54cda54UL, 0x1edad891UL, 0xce6279cfUL,
        0xcd3e7e6fUL, 0x1618b166UL, 0xfd2c1d05UL, 0x848fd2c5UL, 0xf6fb2299UL, 0xf523f357UL, 0xa6327623UL,
        0x93a83531UL, 0x56cccd02UL, 0xacf08162UL, 0x5a75ebb5UL, 0x6e163697UL, 0x88d273ccUL, 0xde966292UL,
        0x81b949d0UL, 0x4c50901bUL, 0x71c65614UL, 0xe6c6c7bdUL, 0x327a140aUL, 0x45e1d006UL, 0xc3f27b9aUL,
        0xc9aa53fdUL, 0x62a80f00UL, 0xbb25bfe2UL, 0x35bdd2f6UL, 0x71126905UL, 0xb2040222UL, 0xb6cbcf7cUL,
        0xcd769c2bUL, 0x53113ec0UL, 0x1640e3d3UL, 0x38abbd60UL, 0x2547adf0UL, 0xba38209cUL, 0xf746ce76UL,
        0x77afa1c5UL, 0x20756060UL, 0x85cbfe4eUL, 0x8ae88dd8UL, 0x7aaaf9b0UL, 0x4cf9aa7eUL, 0x1948c25cUL,
        0x02fb8a8cUL, 0x01c36ae4UL, 0xd6ebe1f9UL, 0x90d4f869UL, 0xa65cdea0UL, 0x3f09252dUL, 0xc208e69fUL,
        0xb74e6132UL, 0xce77e25bUL, 0x578fdfe3UL, 0x3ac372e6UL
    }
};

/* ---- Blowfish and bcrypt -------------------------------------------------- */

typedef struct bf_state {
    unsigned long p[18], s[4][256];
} bf_state_t;

static unsigned long bf_f(const bf_state_t *k, unsigned long x)
{
    return W32((W32(k->s[0][x >> 24] + k->s[1][(x >> 16) & 0xFF]) ^ k->s[2][(x >> 8) & 0xFF]) + k->s[3][x & 0xFF]);
}

static void bf_encrypt(const bf_state_t *k, unsigned long *l, unsigned long *r)
{
    unsigned long left, right;
    int i;
    left = *l;
    right = *r;
    for (i = 0; i < 16; i += 2) {
        left ^= k->p[i];
        right ^= bf_f(k, left);
        right ^= k->p[i + 1];
        left ^= bf_f(k, right);
    }
    *l = right ^ k->p[17];
    *r = left ^ k->p[16];
}

/* The chain over P and the S-boxes from a zero block, without salt. */
static void bf_body(bf_state_t *k)
{
    unsigned long l, r;
    size_t i, j;
    l = r = 0;
    for (i = 0; i < 18; i += 2) {
        bf_encrypt(k, &l, &r);
        k->p[i] = l;
        k->p[i + 1] = r;
    }
    for (i = 0; i < 4; i++)
        for (j = 0; j < 256; j += 2) {
            bf_encrypt(k, &l, &r);
            k->s[i][j] = l;
            k->s[i][j + 1] = r;
        }
}

static const char bf_itoa64[] = "./ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";

static int bf_value(char c)
{
    const char *at;
    at = c ? strchr(bf_itoa64, c) : NULL;
    return at ? (int)(at - bf_itoa64) : -1;
}

/* bcrypt's base 64 of size bytes. */
static size_t bf_encode(char *out, const unsigned char *in, size_t size)
{
    size_t i, n;
    unsigned c1, c2;
    for (i = n = 0; i < size;) {
        c1 = in[i++];
        out[n++] = bf_itoa64[c1 >> 2];
        c1 = (c1 & 0x03) << 4;
        if (i >= size) { out[n++] = bf_itoa64[c1]; break; }
        c2 = in[i++];
        out[n++] = bf_itoa64[c1 | (c2 >> 4)];
        c1 = (c2 & 0x0F) << 2;
        if (i >= size) { out[n++] = bf_itoa64[c1]; break; }
        c2 = in[i++];
        out[n++] = bf_itoa64[c1 | (c2 >> 6)];
        out[n++] = bf_itoa64[c2 & 0x3F];
    }
    out[n] = '\0';
    return n;
}

/* The salt's 16 bytes from its 22 characters; 0 if one is no digit. */
static int bf_decode(unsigned char *out, const char *in)
{
    size_t i, n;
    int c1, c2, c3, c4;
    for (i = n = 0; n < 16; i += 4) {
        c1 = bf_value(in[i]);
        c2 = bf_value(in[i + 1]);
        if (c1 < 0 || c2 < 0) return 0;
        out[n++] = (unsigned char)((c1 << 2) | ((c2 & 0x30) >> 4));
        if (n == 16) break;
        c3 = bf_value(in[i + 2]);
        if (c3 < 0) return 0;
        out[n++] = (unsigned char)(((c2 & 0x0F) << 4) | ((c3 & 0x3C) >> 2));
        c4 = bf_value(in[i + 3]);
        if (c4 < 0) return 0;
        out[n++] = (unsigned char)(((c3 & 0x03) << 6) | c4);
    }
    return 1;
}

/* Openwall's BF_set_key: the key's bytes (its NUL too) round and round
 * into 18 words; bug: $2x$'s sign extension; safety: $2a$'s measure
 * against passwords the bug would make collide. */
static void bf_set_key(const char *key, unsigned long expanded[18], unsigned long initial[18], int bug, int safety)
{
    const char *at;
    unsigned long sign, diff, word[2], fix;
    int i, j;
    at = key;
    sign = diff = 0;
    for (i = 0; i < 18; i++) {
        word[0] = word[1] = 0;
        for (j = 0; j < 4; j++) {
            unsigned char c;
            c = (unsigned char)*at;
            word[0] = W32((word[0] << 8) | c);
            word[1] = W32((word[1] << 8) | (c & 0x80 ? 0xFFFFFF00UL | c : c));
            if (j) sign |= word[1] & 0x80;
            if (!*at) at = key;
            else at++;
        }
        diff |= word[0] ^ word[1];
        expanded[i] = word[bug];
        initial[i] = bf_init_p[i] ^ word[bug];
    }
    diff |= diff >> 16;
    diff &= 0xFFFF;
    diff += 0xFFFF;
    sign <<= 9;
    fix = sign & W32(~diff) & (safety ? 0x10000UL : 0);
    initial[0] ^= fix;
}

static db_status_t crypt_fail(db_t *db)
{
    return db_fail_state(db, "39000", DB_ERROR, 0, "crypt(3) returned NULL");
}

/* Checked every 2^k rounds: a statement's timeout and cancel. */
static int crypt_stopped(db_t *db)
{
    return (db->progress_interval || db->progress) && db_progress_stop(db);
}

/* bcrypt of key with setting "$2a$NN$" and 22 salt characters. */
static db_status_t bcrypt(db_t *db, const char *key, const char *setting, char *out)
{
    static const unsigned long magic[6] = {
        0x4f727068UL, 0x65616e42UL, 0x65686f6cUL, 0x64657253UL, 0x63727944UL, 0x6f756274UL
    };
    bf_state_t *k;
    unsigned long expanded[18], salt[4], l, r, count, rounds, word[6];
    unsigned char bytes[24], raw[16];
    int i, j, subtype;
    subtype = setting[2];
    if (setting[0] != '$' || setting[1] != '2' || !strchr("abxy", subtype) || !subtype || setting[3] != '$' ||
        setting[4] < '0' || setting[4] > '3' || setting[5] < '0' || setting[5] > '9' || setting[6] != '$')
        return crypt_fail(db);
    rounds = (unsigned long)((setting[4] - '0') * 10 + (setting[5] - '0'));
    if (rounds < 4 || rounds > 31 || strlen(setting) < 29 || !bf_decode(raw, setting + 7)) return crypt_fail(db);
    for (i = 0; i < 4; i++)
        salt[i] = ((unsigned long)raw[4 * i] << 24) | ((unsigned long)raw[4 * i + 1] << 16) |
                  ((unsigned long)raw[4 * i + 2] << 8) | raw[4 * i + 3];
    k = (bf_state_t *)db_alloc(db, sizeof(*k));
    if (!k) return db_alloc_error(db);
    bf_set_key(key, expanded, k->p, subtype == 'x', subtype == 'a');
    memcpy(k->s, bf_init_s, sizeof(k->s));
    l = r = 0;
    for (i = 0; i < 18; i += 2) {
        l ^= salt[i & 2];
        r ^= salt[(i & 2) + 1];
        bf_encrypt(k, &l, &r);
        k->p[i] = l;
        k->p[i + 1] = r;
    }
    for (i = 0; i < 4; i++)
        for (j = 0; j < 256; j += 4) {
            l ^= salt[2];
            r ^= salt[3];
            bf_encrypt(k, &l, &r);
            k->s[i][j] = l;
            k->s[i][j + 1] = r;
            l ^= salt[0];
            r ^= salt[1];
            bf_encrypt(k, &l, &r);
            k->s[i][j + 2] = l;
            k->s[i][j + 3] = r;
        }
    for (count = 1UL << rounds; count; count--) {
        for (i = 0; i < 18; i++) k->p[i] ^= expanded[i];
        bf_body(k);
        for (i = 0; i < 16; i += 4) {
            k->p[i] ^= salt[0];
            k->p[i + 1] ^= salt[1];
            k->p[i + 2] ^= salt[2];
            k->p[i + 3] ^= salt[3];
        }
        k->p[16] ^= salt[0];
        k->p[17] ^= salt[1];
        bf_body(k);
        if (!(count & 255) && crypt_stopped(db)) {
            db_free(db, k);
            return db->error.code;
        }
    }
    for (i = 0; i < 6; i += 2) {
        l = magic[i];
        r = magic[i + 1];
        for (j = 0; j < 64; j++) bf_encrypt(k, &l, &r);
        word[i] = l;
        word[i + 1] = r;
    }
    db_free(db, k);
    for (i = 0; i < 24; i++) bytes[i] = (unsigned char)(word[i / 4] >> (24 - 8 * (i % 4)));
    memcpy(out, setting, 7);
    bf_encode(out + 7, raw, 16);
    bf_encode(out + 29, bytes, 23);
    return DB_OK;
}

/* ---- md5crypt -------------------------------------------------------------- */

static const char itoa64[] = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

static size_t to64(char *out, unsigned long v, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        out[i] = itoa64[v & 0x3F];
        v >>= 6;
    }
    return (size_t)n;
}

/* Poul-Henning Kamp's md5crypt: "$1$", at most 8 salt characters. */
static db_status_t md5crypt(db_t *db, const char *key, const char *setting, char *out)
{
    const char *salt;
    unsigned char final[16], alt[16], *buffer;
    size_t key_size, salt_size, i, n, room;
    long left;
    salt = setting + 3;
    for (salt_size = 0; salt_size < 8 && salt[salt_size] && salt[salt_size] != '$'; salt_size++) continue;
    key_size = strlen(key);
    if (key_size > DB_NONE / 4 - 64) return crypt_fail(db);
    room = 3 * key_size + 64;
    buffer = (unsigned char *)db_alloc(db, room);
    if (!buffer) return db_alloc_error(db);
    /* alt = MD5(key salt key) */
    n = 0;
    memcpy(buffer, key, key_size);
    memcpy(buffer + key_size, salt, salt_size);
    memcpy(buffer + key_size + salt_size, key, key_size);
    db_md5_digest(buffer, 2 * key_size + salt_size, alt);
    /* final = MD5(key "$1$" salt alt... bits) */
    memcpy(buffer, key, key_size);
    memcpy(buffer + key_size, "$1$", 3);
    memcpy(buffer + key_size + 3, salt, salt_size);
    n = key_size + 3 + salt_size;
    for (left = (long)key_size; left > 0; left -= 16) {
        memcpy(buffer + n, alt, left > 16 ? 16 : (size_t)left);
        n += left > 16 ? 16 : (size_t)left;
    }
    for (i = key_size; i; i >>= 1) buffer[n++] = (unsigned char)(i & 1 ? 0 : key[0]);
    db_md5_digest(buffer, n, final);
    for (i = 0; i < 1000; i++) {
        n = 0;
        if (i & 1) { memcpy(buffer, key, key_size); n = key_size; }
        else { memcpy(buffer, final, 16); n = 16; }
        if (i % 3) { memcpy(buffer + n, salt, salt_size); n += salt_size; }
        if (i % 7) { memcpy(buffer + n, key, key_size); n += key_size; }
        if (i & 1) { memcpy(buffer + n, final, 16); n += 16; }
        else { memcpy(buffer + n, key, key_size); n += key_size; }
        db_md5_digest(buffer, n, final);
    }
    db_free(db, buffer);
    memcpy(out, "$1$", 3);
    memcpy(out + 3, salt, salt_size);
    n = 3 + salt_size;
    out[n++] = '$';
    n += to64(out + n, ((unsigned long)final[0] << 16) | ((unsigned long)final[6] << 8) | final[12], 4);
    n += to64(out + n, ((unsigned long)final[1] << 16) | ((unsigned long)final[7] << 8) | final[13], 4);
    n += to64(out + n, ((unsigned long)final[2] << 16) | ((unsigned long)final[8] << 8) | final[14], 4);
    n += to64(out + n, ((unsigned long)final[3] << 16) | ((unsigned long)final[9] << 8) | final[15], 4);
    n += to64(out + n, ((unsigned long)final[4] << 16) | ((unsigned long)final[10] << 8) | final[5], 4);
    n += to64(out + n, final[11], 2);
    out[n] = '\0';
    return DB_OK;
}

/* ---- SHA-crypt ----------------------------------------------------------- */

/* SHA-256 and SHA-512 a piece at a time (digest.c's blocks). */
typedef struct sha {
    unsigned long h[16];
    unsigned char block[128];
    size_t used, block_size;
    unsigned long bytes;            /* Below 2^32: the inputs here are short. */
} sha_t;

static void sha_start(sha_t *c, int wide)
{
    static const unsigned long start256[8] = {
        0x6a09e667UL, 0xbb67ae85UL, 0x3c6ef372UL, 0xa54ff53aUL, 0x510e527fUL, 0x9b05688cUL, 0x1f83d9abUL,
        0x5be0cd19UL
    };
    static const unsigned long start512[16] = {
        0x6a09e667UL, 0xf3bcc908UL, 0xbb67ae85UL, 0x84caa73bUL, 0x3c6ef372UL, 0xfe94f82bUL, 0xa54ff53aUL,
        0x5f1d36f1UL, 0x510e527fUL, 0xade682d1UL, 0x9b05688cUL, 0x2b3e6c1fUL, 0x1f83d9abUL, 0xfb41bd6bUL,
        0x5be0cd19UL, 0x137e2179UL
    };
    memset(c, 0, sizeof(*c));
    c->block_size = wide ? 128 : 64;
    if (wide) memcpy(c->h, start512, sizeof(start512));
    else memcpy(c->h, start256, sizeof(start256));
}

static void sha_compress(sha_t *c)
{
    if (c->block_size == 64) db_sha256_compress(c->h, c->block);
    else db_sha512_compress(c->h, c->block);
}

static void sha_add(sha_t *c, const void *data, size_t size)
{
    const unsigned char *p;
    size_t take;
    p = (const unsigned char *)data;
    c->bytes = W32(c->bytes + (unsigned long)size);
    while (size) {
        take = c->block_size - c->used < size ? c->block_size - c->used : size;
        memcpy(c->block + c->used, p, take);
        c->used += take;
        p += take;
        size -= take;
        if (c->used == c->block_size) {
            sha_compress(c);
            c->used = 0;
        }
    }
}

/* The digest (32 or 64 bytes). */
static size_t sha_end(sha_t *c, unsigned char *out)
{
    size_t length_at, i, words;
    unsigned long bits;
    bits = c->bytes;
    c->block[c->used++] = 0x80;
    length_at = c->block_size - (c->block_size == 64 ? 8 : 16);
    if (c->used > length_at) {
        memset(c->block + c->used, 0, c->block_size - c->used);
        sha_compress(c);
        c->used = 0;
    }
    memset(c->block + c->used, 0, c->block_size - c->used);
    c->block[c->block_size - 1] = (unsigned char)(bits << 3);
    c->block[c->block_size - 2] = (unsigned char)(bits >> 5);
    c->block[c->block_size - 3] = (unsigned char)(bits >> 13);
    c->block[c->block_size - 4] = (unsigned char)(bits >> 21);
    c->block[c->block_size - 5] = (unsigned char)(bits >> 29);
    sha_compress(c);
    words = c->block_size == 64 ? 8 : 16;
    for (i = 0; i < 4 * words; i++) out[i] = (unsigned char)(c->h[i / 4] >> (24 - 8 * (i % 4)));
    return 4 * words;
}

/* Ulrich Drepper's SHA-crypt: "$5$" or "$6$", "rounds=N$" (1000 to
 * 999999999, 5000 by default) and at most 16 salt characters. */
static db_status_t shacrypt(db_t *db, const char *key, const char *setting, char *out)
{
    static const unsigned char order256[33] = {
        0, 10, 20, 21, 1, 11, 12, 22, 2, 3, 13, 23, 24, 4, 14, 15, 25, 5, 6, 16, 26, 27, 7, 17, 18, 28, 8, 9,
        19, 29, 99, 31, 30
    };
    static const unsigned char order512[66] = {
        0, 21, 42, 22, 43, 1, 44, 2, 23, 3, 24, 45, 25, 46, 4, 47, 5, 26, 6, 27, 48, 28, 49, 7, 50, 8, 29, 9, 30,
        51, 31, 52, 10, 53, 11, 32, 12, 33, 54, 34, 55, 13, 56, 14, 35, 15, 36, 57, 37, 58, 16, 59, 17, 38, 18,
        39, 60, 40, 61, 19, 62, 20, 41, 99, 99, 63
    };
    sha_t c, alt;
    unsigned char a[64], b[64], dp[64], ds[64], *pseq, sseq[16];
    const char *salt, *at;
    const unsigned char *order;
    size_t key_size, salt_size, size, i, n, groups;
    unsigned long rounds, r;
    int wide, custom;
    wide = setting[1] == '6';
    salt = setting + 3;
    rounds = 5000;
    custom = 0;
    if (!strncmp(salt, "rounds=", 7)) {
        char *end;
        unsigned long asked;
        at = salt + 7;
        if (*at < '0' || *at > '9') return crypt_fail(db);
        asked = strtoul(at, &end, 10);
        if (*end != '$') return crypt_fail(db);
        rounds = asked < 1000 ? 1000 : asked > 999999999UL ? 999999999UL : asked;
        custom = 1;
        salt = end + 1;
    }
    for (salt_size = 0; salt_size < 16 && salt[salt_size] && salt[salt_size] != '$'; salt_size++) continue;
    key_size = strlen(key);
    /* Its byte counts stay below 2^32: H(key repeated) is key_size^2. */
    if (key_size > 65535) return crypt_fail(db);
    /* B = H(key salt key) */
    sha_start(&c, wide);
    sha_add(&c, key, key_size);
    sha_add(&c, salt, salt_size);
    sha_add(&c, key, key_size);
    size = sha_end(&c, b);
    /* A = H(key salt B... bits) */
    sha_start(&c, wide);
    sha_add(&c, key, key_size);
    sha_add(&c, salt, salt_size);
    for (n = key_size; n > size; n -= size) sha_add(&c, b, size);
    sha_add(&c, b, n);
    for (n = key_size; n; n >>= 1) {
        if (n & 1) sha_add(&c, b, size);
        else sha_add(&c, key, key_size);
    }
    sha_end(&c, a);
    /* The key's sequence, from H(key repeated) */
    sha_start(&alt, wide);
    for (n = 0; n < key_size; n++) {
        sha_add(&alt, key, key_size);
        if (!(n & 1023) && n && crypt_stopped(db)) return db->error.code;
    }
    sha_end(&alt, dp);
    pseq = (unsigned char *)db_alloc(db, key_size + 1);
    if (!pseq) return db_alloc_error(db);
    for (n = 0; n < key_size; n++) pseq[n] = dp[n % size];
    /* The salt's, from H(salt repeated 16 + A[0] times) */
    sha_start(&alt, wide);
    for (n = 0; n < 16U + a[0]; n++) sha_add(&alt, salt, salt_size);
    sha_end(&alt, ds);
    memcpy(sseq, ds, salt_size);
    for (r = 0; r < rounds; r++) {
        sha_start(&c, wide);
        if (r & 1) sha_add(&c, pseq, key_size);
        else sha_add(&c, a, size);
        if (r % 3) sha_add(&c, sseq, salt_size);
        if (r % 7) sha_add(&c, pseq, key_size);
        if (r & 1) sha_add(&c, a, size);
        else sha_add(&c, pseq, key_size);
        sha_end(&c, a);
        if (!(r & 4095) && r && crypt_stopped(db)) {
            db_free(db, pseq);
            return db->error.code;
        }
    }
    db_free(db, pseq);
    n = (size_t)sprintf(out, "$%c$", wide ? '6' : '5');
    if (custom) n += (size_t)sprintf(out + n, "rounds=%lu$", rounds);
    memcpy(out + n, salt, salt_size);
    n += salt_size;
    out[n++] = '$';
    order = wide ? order512 : order256;
    groups = wide ? 22 : 11;
    for (i = 0; i < groups; i++) {
        unsigned long w;
        int digits, k;
        w = 0;
        for (k = 0; k < 3; k++) {
            unsigned char byte;
            byte = order[3 * i + k];
            w = (w << 8) | (byte == 99 ? 0 : a[byte]);
        }
        digits = i + 1 < groups ? 4 : wide ? 2 : 3;
        n += to64(out + n, w, digits);
    }
    out[n] = '\0';
    return DB_OK;
}

/* ---- the functions ------------------------------------------------------- */

/* crypt(password, salt): the hash the salt's method makes; a hash given as
 * the salt (it starts with its salt) checks a password: crypt(pw, h) = h. */
db_status_t db_crypt(db_stmt_t *s, const db_text_t *password, const db_text_t *salt, db_value_t *out)
{
    db_t *db;
    char *key, *setting, result[200], *dst;
    db_status_t status;
    size_t n;
    db = s->db;
    key = db_copy(db, password->data, password->size);
    setting = db_copy(db, salt->data, salt->size < 160 ? salt->size : 160);
    if (!key || !setting) {
        db_free(db, key);
        db_free(db, setting);
        return db_alloc_error(db);
    }
    /* A key ends at its first NUL byte, as C's strings do. */
    if (!strncmp(setting, "$2", 2)) status = bcrypt(db, key, setting, result);
    else if (!strncmp(setting, "$1$", 3)) status = md5crypt(db, key, setting, result);
    else if (!strncmp(setting, "$5$", 3) || !strncmp(setting, "$6$", 3)) status = shacrypt(db, key, setting, result);
    else status = db_fail_state(db, "0A000", DB_UNSUPPORTED, 0,
                                "crypt with a DES-based salt (two characters, or _) is not supported");
    memset(key, 0, password->size);
    db_free(db, key);
    db_free(db, setting);
    if (status != DB_OK) return status;
    n = strlen(result);
    dst = (char *)db_text_alloc(s, n + 1);
    if (!dst) return db_alloc_error(db);
    memcpy(dst, result, n + 1);
    out->type = DB_TEXT;
    out->u.basic.text.data = dst;
    out->u.basic.text.size = n;
    return DB_OK;
}

/* gen_salt(type [, rounds]): a new salt for bf, md5, sha256crypt or
 * sha512crypt, as pgcrypto makes them. */
db_status_t db_gen_salt(db_stmt_t *s, const db_text_t *type, int rounded, long rounds, db_value_t *out)
{
    db_t *db;
    char name[16], salt[64], *dst;
    unsigned char random[16];
    size_t i, n;
    db = s->db;
    for (i = 0; i < type->size && i + 1 < sizeof(name); i++)
        name[i] = type->data[i] >= 'A' && type->data[i] <= 'Z' ? (char)(type->data[i] + 32) : type->data[i];
    name[i] = '\0';
    if (i < type->size) name[0] = '\0';
    if (!db_random_bytes(random, sizeof(random)))
        for (i = 0; i < sizeof(random); i++) random[i] = (unsigned char)db_random32(db);
    if (!strcmp(name, "bf")) {
        if (!rounded) rounds = 6;
        if (rounds < 4 || rounds > 31) goto bad_rounds;
        n = (size_t)sprintf(salt, "$2a$%02ld$", rounds);
        bf_encode(salt + n, random, 16);
    } else if (!strcmp(name, "md5")) {
        if (rounded && rounds) goto bad_rounds;
        strcpy(salt, "$1$");
        n = 3;
        for (i = 0; i < 6; i += 3)
            n += to64(salt + n, (unsigned long)random[i] | ((unsigned long)random[i + 1] << 8) |
                                ((unsigned long)random[i + 2] << 16), 4);
        salt[n] = '\0';
    } else if (!strcmp(name, "sha256crypt") || !strcmp(name, "sha512crypt")) {
        if (!rounded) rounds = 5000;
        if (rounds < 1000 || rounds > 999999999L) goto bad_rounds;
        n = (size_t)sprintf(salt, "$%c$rounds=%ld$", name[3] == '2' ? '5' : '6', rounds);
        for (i = 0; i < 12; i += 3)
            n += to64(salt + n, (unsigned long)random[i] | ((unsigned long)random[i + 1] << 8) |
                                ((unsigned long)random[i + 2] << 16), 4);
        salt[n] = '\0';
    } else if (!strcmp(name, "des") || !strcmp(name, "xdes")) {
        return db_fail_state(db, "0A000", DB_UNSUPPORTED, 0, "gen_salt: DES-based salts are not supported");
    } else return db_fail_state(db, "22023", DB_RANGE, 0, "gen_salt: Unknown salt algorithm");
    n = strlen(salt);
    dst = (char *)db_text_alloc(s, n + 1);
    if (!dst) return db_alloc_error(db);
    memcpy(dst, salt, n + 1);
    out->type = DB_TEXT;
    out->u.basic.text.data = dst;
    out->u.basic.text.size = n;
    return DB_OK;
bad_rounds:
    return db_fail_state(db, "22023", DB_RANGE, 0, "gen_salt: Incorrect number of rounds");
}
