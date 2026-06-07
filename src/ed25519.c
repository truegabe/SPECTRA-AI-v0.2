/* ed25519.c — minimal correct Ed25519 for SPECTRA (RFC 8032 / ref10 style).
 *
 * Field: GF(2^255-19)   Group: Twisted Edwards curve
 * Hash:  SHA-512 (embedded)
 * RNG:   BCryptGenRandom (Windows) / /dev/urandom (POSIX)
 */

#include "ed25519.h"
#include <string.h>
#include <stdlib.h>

#ifdef _WIN32
#  include <windows.h>
#  include <bcrypt.h>
#else
#  include <stdio.h>
#endif

/* =========================================================================
 * SHA-512
 * ======================================================================= */
typedef struct { uint64_t state[8]; uint64_t count[2]; uint8_t buf[128]; unsigned bl; } S512;

static const uint64_t K512[80] = {
    UINT64_C(0x428a2f98d728ae22),UINT64_C(0x7137449123ef65cd),UINT64_C(0xb5c0fbcfec4d3b2f),UINT64_C(0xe9b5dba58189dbbc),
    UINT64_C(0x3956c25bf348b538),UINT64_C(0x59f111f1b605d019),UINT64_C(0x923f82a4af194f9b),UINT64_C(0xab1c5ed5da6d8118),
    UINT64_C(0xd807aa98a3030242),UINT64_C(0x12835b0145706fbe),UINT64_C(0x243185be4ee4b28c),UINT64_C(0x550c7dc3d5ffb4e2),
    UINT64_C(0x72be5d74f27b896f),UINT64_C(0x80deb1fe3b1696b1),UINT64_C(0x9bdc06a725c71235),UINT64_C(0xc19bf174cf692694),
    UINT64_C(0xe49b69c19ef14ad2),UINT64_C(0xefbe4786384f25e3),UINT64_C(0x0fc19dc68b8cd5b5),UINT64_C(0x240ca1cc77ac9c65),
    UINT64_C(0x2de92c6f592b0275),UINT64_C(0x4a7484aa6ea6e483),UINT64_C(0x5cb0a9dcbd41fbd4),UINT64_C(0x76f988da831153b5),
    UINT64_C(0x983e5152ee66dfab),UINT64_C(0xa831c66d2db43210),UINT64_C(0xb00327c898fb213f),UINT64_C(0xbf597fc7beef0ee4),
    UINT64_C(0xc6e00bf33da88fc2),UINT64_C(0xd5a79147930aa725),UINT64_C(0x06ca6351e003826f),UINT64_C(0x142929670a0e6e70),
    UINT64_C(0x27b70a8546d22ffc),UINT64_C(0x2e1b21385c26c926),UINT64_C(0x4d2c6dfc5ac42aed),UINT64_C(0x53380d139d95b3df),
    UINT64_C(0x650a73548baf63de),UINT64_C(0x766a0abb3c77b2a8),UINT64_C(0x81c2c92e47edaee6),UINT64_C(0x92722c851482353b),
    UINT64_C(0xa2bfe8a14cf10364),UINT64_C(0xa81a664bbc423001),UINT64_C(0xc24b8b70d0f89791),UINT64_C(0xc76c51a30654be30),
    UINT64_C(0xd192e819d6ef5218),UINT64_C(0xd69906245565a910),UINT64_C(0xf40e35855771202a),UINT64_C(0x106aa07032bbd1b8),
    UINT64_C(0x19a4c116b8d2d0c8),UINT64_C(0x1e376c085141ab53),UINT64_C(0x2748774cdf8eeb99),UINT64_C(0x34b0bcb5e19b48a8),
    UINT64_C(0x391c0cb3c5c95a63),UINT64_C(0x4ed8aa4ae3418acb),UINT64_C(0x5b9cca4f7763e373),UINT64_C(0x682e6ff3d6b2b8a3),
    UINT64_C(0x748f82ee5defb2fc),UINT64_C(0x78a5636f43172f60),UINT64_C(0x84c87814a1f0ab72),UINT64_C(0x8cc702081a6439ec),
    UINT64_C(0x90befffa23631e28),UINT64_C(0xa4506cebde82bde9),UINT64_C(0xbef9a3f7b2c67915),UINT64_C(0xc67178f2e372532b),
    UINT64_C(0xca273eceea26619c),UINT64_C(0xd186b8c721c0c207),UINT64_C(0xeada7dd6cde0eb1e),UINT64_C(0xf57d4f7fee6ed178),
    UINT64_C(0x06f067aa72176fba),UINT64_C(0x0a637dc5a2c898a6),UINT64_C(0x113f9804bef90dae),UINT64_C(0x1b710b35131c471b),
    UINT64_C(0x28db77f523047d84),UINT64_C(0x32caab7b40c72493),UINT64_C(0x3c9ebe0a15c9bebc),UINT64_C(0x431d67c49c100d4c),
    UINT64_C(0x4cc5d4becb3e42b6),UINT64_C(0x597f299cfc657e2a),UINT64_C(0x5fcb6fab3ad6faec),UINT64_C(0x6c44198c4a475817)
};

#define R64(x,n) (((x)>>(n))|((x)<<(64-(n))))

static void s512_compress(S512 *c, const uint8_t blk[128]) {
    uint64_t w[80]; int i;
    for(i=0;i<16;i++){int j;w[i]=0;for(j=0;j<8;j++)w[i]=(w[i]<<8)|blk[i*8+j];}
    for(i=16;i<80;i++){
        uint64_t s0=R64(w[i-15],1)^R64(w[i-15],8)^(w[i-15]>>7);
        uint64_t s1=R64(w[i-2],19)^R64(w[i-2],61)^(w[i-2]>>6);
        w[i]=w[i-16]+s0+w[i-7]+s1;
    }
    uint64_t a=c->state[0],b=c->state[1],cv=c->state[2],d=c->state[3];
    uint64_t e=c->state[4],f=c->state[5],g=c->state[6],h=c->state[7];
    for(i=0;i<80;i++){
        uint64_t S1=R64(e,14)^R64(e,18)^R64(e,41);
        uint64_t ch=(e&f)^((~e)&g);
        uint64_t t1=h+S1+ch+K512[i]+w[i];
        uint64_t S0=R64(a,28)^R64(a,34)^R64(a,39);
        uint64_t mj=(a&b)^(a&cv)^(b&cv);
        uint64_t t2=S0+mj;
        h=g;g=f;f=e;e=d+t1;d=cv;cv=b;b=a;a=t1+t2;
    }
    c->state[0]+=a;c->state[1]+=b;c->state[2]+=cv;c->state[3]+=d;
    c->state[4]+=e;c->state[5]+=f;c->state[6]+=g;c->state[7]+=h;
}
static void s512_init(S512 *c){
    c->state[0]=UINT64_C(0x6a09e667f3bcc908);c->state[1]=UINT64_C(0xbb67ae8584caa73b);
    c->state[2]=UINT64_C(0x3c6ef372fe94f82b);c->state[3]=UINT64_C(0xa54ff53a5f1d36f1);
    c->state[4]=UINT64_C(0x510e527fade682d1);c->state[5]=UINT64_C(0x9b05688c2b3e6c1f);
    c->state[6]=UINT64_C(0x1f83d9abfb41bd6b);c->state[7]=UINT64_C(0x5be0cd19137e2179);
    c->count[0]=c->count[1]=0;c->bl=0;
}
static void s512_update(S512 *c, const uint8_t *d, size_t n){
    while(n>0){unsigned tk=128-c->bl;if(tk>(unsigned)n)tk=(unsigned)n;
        memcpy(c->buf+c->bl,d,tk);c->bl+=tk;d+=tk;n-=tk;
        c->count[0]+=(uint64_t)tk*8;if(c->count[0]<(uint64_t)tk*8)c->count[1]++;
        if(c->bl==128){s512_compress(c,c->buf);c->bl=0;}
    }
}
static void s512_final(S512 *c, uint8_t out[64]){
    uint64_t lo=c->count[0],hi=c->count[1];int i;
    c->buf[c->bl++]=0x80;
    if(c->bl>112){while(c->bl<128)c->buf[c->bl++]=0;s512_compress(c,c->buf);c->bl=0;}
    while(c->bl<112)c->buf[c->bl++]=0;
    for(i=7;i>=0;i--)c->buf[c->bl++]=(uint8_t)(hi>>(i*8));
    for(i=7;i>=0;i--)c->buf[c->bl++]=(uint8_t)(lo>>(i*8));
    s512_compress(c,c->buf);
    for(i=0;i<8;i++){int j;for(j=7;j>=0;j--)out[i*8+(7-j)]=(uint8_t)(c->state[i]>>(j*8));}
}
static void sha512_of(const uint8_t *a,size_t an, uint8_t out[64]){S512 c;s512_init(&c);s512_update(&c,a,an);s512_final(&c,out);}
static void sha512_cat2(const uint8_t *a,size_t an,const uint8_t *b,size_t bn, uint8_t out[64]){
    S512 c;s512_init(&c);s512_update(&c,a,an);s512_update(&c,b,bn);s512_final(&c,out);}
static void sha512_cat3(const uint8_t *a,size_t an,const uint8_t *b,size_t bn,
                        const uint8_t *d,size_t dn, uint8_t out[64]){
    S512 c;s512_init(&c);s512_update(&c,a,an);s512_update(&c,b,bn);s512_update(&c,d,dn);s512_final(&c,out);}

/* =========================================================================
 * Field GF(2^255-19)  — 10-limb radix-2^25.5 representation
 * ======================================================================= */
typedef int32_t fe[10];

static void fe0(fe h){int i;for(i=0;i<10;i++)h[i]=0;}
static void fe1(fe h){fe0(h);h[0]=1;}
static void fecopy(fe h,const fe f){int i;for(i=0;i<10;i++)h[i]=f[i];}
static void feadd(fe h,const fe f,const fe g){int i;for(i=0;i<10;i++)h[i]=f[i]+g[i];}
static void fesub(fe h,const fe f,const fe g){int i;for(i=0;i<10;i++)h[i]=f[i]-g[i];}
static void feneg(fe h,const fe f){int i;for(i=0;i<10;i++)h[i]=-f[i];}

static void feload(fe h,const uint8_t s[32]){
    int64_t h0=(int64_t)s[0]|((int64_t)s[1]<<8)|((int64_t)s[2]<<16)|((int64_t)s[3]<<24);
    int64_t h1=(int64_t)s[4]|((int64_t)s[5]<<8)|((int64_t)s[6]<<16)|((int64_t)s[7]<<24);
    int64_t h2=(int64_t)s[8]|((int64_t)s[9]<<8)|((int64_t)s[10]<<16)|((int64_t)s[11]<<24);
    int64_t h3=(int64_t)s[12]|((int64_t)s[13]<<8)|((int64_t)s[14]<<16)|((int64_t)s[15]<<24);
    int64_t h4=(int64_t)s[16]|((int64_t)s[17]<<8)|((int64_t)s[18]<<16)|((int64_t)s[19]<<24);
    int64_t h5=(int64_t)s[20]|((int64_t)s[21]<<8)|((int64_t)s[22]<<16)|((int64_t)s[23]<<24);
    int64_t h6=(int64_t)s[24]|((int64_t)s[25]<<8)|((int64_t)s[26]<<16)|((int64_t)s[27]<<24);
    int64_t h7=(int64_t)s[28]|((int64_t)s[29]<<8)|((int64_t)s[30]<<16)|((int64_t)s[31]<<24);
    h7&=0x7fffffff;
    h[0]=(int32_t)(h0&0x3ffffff);
    h[1]=(int32_t)((h0>>26|h1<<6)&0x1ffffff);
    h[2]=(int32_t)((h1>>19|h2<<13)&0x3ffffff);
    h[3]=(int32_t)((h2>>13|h3<<19)&0x1ffffff);
    h[4]=(int32_t)((h3>>6)&0x3ffffff);
    h[5]=(int32_t)(h4&0x1ffffff);
    h[6]=(int32_t)((h4>>25|h5<<7)&0x3ffffff);
    h[7]=(int32_t)((h5>>19|h6<<13)&0x1ffffff);
    h[8]=(int32_t)((h6>>12|h7<<20)&0x3ffffff);
    h[9]=(int32_t)((h7>>6)&0x1ffffff);
}

static void festore(uint8_t s[32],const fe h){
    int32_t h0=h[0],h1=h[1],h2=h[2],h3=h[3],h4=h[4];
    int32_t h5=h[5],h6=h[6],h7=h[7],h8=h[8],h9=h[9];
    int32_t q=(19*h9+(1<<24))>>25;
    q=(h0+q)>>26;q=(h1+q)>>25;q=(h2+q)>>26;q=(h3+q)>>25;
    q=(h4+q)>>26;q=(h5+q)>>25;q=(h6+q)>>26;q=(h7+q)>>25;
    q=(h8+q)>>26;q=(h9+q)>>25;
    h0+=19*q;
    int32_t c;
    c=h0>>26;h1+=c;h0-=c<<26;c=h1>>25;h2+=c;h1-=c<<25;
    c=h2>>26;h3+=c;h2-=c<<26;c=h3>>25;h4+=c;h3-=c<<25;
    c=h4>>26;h5+=c;h4-=c<<26;c=h5>>25;h6+=c;h5-=c<<25;
    c=h6>>26;h7+=c;h6-=c<<26;c=h7>>25;h8+=c;h7-=c<<25;
    c=h8>>26;h9+=c;h8-=c<<26;c=h9>>25;h9-=c<<25;  /* clear bit 255 (ref10) */
    s[0]=(uint8_t)(h0);s[1]=(uint8_t)(h0>>8);s[2]=(uint8_t)(h0>>16);
    s[3]=(uint8_t)(h0>>24|h1<<2);s[4]=(uint8_t)(h1>>6);s[5]=(uint8_t)(h1>>14);
    s[6]=(uint8_t)(h1>>22|h2<<3);s[7]=(uint8_t)(h2>>5);s[8]=(uint8_t)(h2>>13);
    s[9]=(uint8_t)(h2>>21|h3<<5);s[10]=(uint8_t)(h3>>3);s[11]=(uint8_t)(h3>>11);
    s[12]=(uint8_t)(h3>>19|h4<<6);s[13]=(uint8_t)(h4>>2);s[14]=(uint8_t)(h4>>10);
    s[15]=(uint8_t)(h4>>18);s[16]=(uint8_t)(h5);s[17]=(uint8_t)(h5>>8);
    s[18]=(uint8_t)(h5>>16);s[19]=(uint8_t)(h5>>24|h6<<1);s[20]=(uint8_t)(h6>>7);
    s[21]=(uint8_t)(h6>>15);s[22]=(uint8_t)(h6>>23|h7<<3);s[23]=(uint8_t)(h7>>5);
    s[24]=(uint8_t)(h7>>13);s[25]=(uint8_t)(h7>>21|h8<<4);s[26]=(uint8_t)(h8>>4);
    s[27]=(uint8_t)(h8>>12);s[28]=(uint8_t)(h8>>20|h9<<6);s[29]=(uint8_t)(h9>>2);
    s[30]=(uint8_t)(h9>>10);s[31]=(uint8_t)(h9>>18);
}

static void femul(fe h,const fe f,const fe g){
    int32_t f0=f[0],f1=f[1],f2=f[2],f3=f[3],f4=f[4],f5=f[5],f6=f[6],f7=f[7],f8=f[8],f9=f[9];
    int32_t g0=g[0],g1=g[1],g2=g[2],g3=g[3],g4=g[4],g5=g[5],g6=g[6],g7=g[7],g8=g[8],g9=g[9];
    int32_t g1_19=19*g1,g2_19=19*g2,g3_19=19*g3,g4_19=19*g4,g5_19=19*g5;
    int32_t g6_19=19*g6,g7_19=19*g7,g8_19=19*g8,g9_19=19*g9;
    int32_t f1_2=2*f1,f3_2=2*f3,f5_2=2*f5,f7_2=2*f7,f9_2=2*f9;
    /* Accumulate in 128-bit: the p1p1 intermediates produced by ge_dbl/ge_add
     * can push a few limbs high enough that the 10-term sum-of-products would
     * overflow int64 for some inputs (observed as a wrong result after ~108
     * doublings).  __int128 removes that ceiling. */
    __int128 h0=(__int128)f0*g0+(__int128)f1_2*g9_19+(__int128)f2*g8_19+(__int128)f3_2*g7_19+(__int128)f4*g6_19+(__int128)f5_2*g5_19+(__int128)f6*g4_19+(__int128)f7_2*g3_19+(__int128)f8*g2_19+(__int128)f9_2*g1_19;
    __int128 h1=(__int128)f0*g1+(__int128)f1*g0+(__int128)f2*g9_19+(__int128)f3*g8_19+(__int128)f4*g7_19+(__int128)f5*g6_19+(__int128)f6*g5_19+(__int128)f7*g4_19+(__int128)f8*g3_19+(__int128)f9*g2_19;
    __int128 h2=(__int128)f0*g2+(__int128)f1_2*g1+(__int128)f2*g0+(__int128)f3_2*g9_19+(__int128)f4*g8_19+(__int128)f5_2*g7_19+(__int128)f6*g6_19+(__int128)f7_2*g5_19+(__int128)f8*g4_19+(__int128)f9_2*g3_19;
    __int128 h3=(__int128)f0*g3+(__int128)f1*g2+(__int128)f2*g1+(__int128)f3*g0+(__int128)f4*g9_19+(__int128)f5*g8_19+(__int128)f6*g7_19+(__int128)f7*g6_19+(__int128)f8*g5_19+(__int128)f9*g4_19;
    __int128 h4=(__int128)f0*g4+(__int128)f1_2*g3+(__int128)f2*g2+(__int128)f3_2*g1+(__int128)f4*g0+(__int128)f5_2*g9_19+(__int128)f6*g8_19+(__int128)f7_2*g7_19+(__int128)f8*g6_19+(__int128)f9_2*g5_19;
    __int128 h5=(__int128)f0*g5+(__int128)f1*g4+(__int128)f2*g3+(__int128)f3*g2+(__int128)f4*g1+(__int128)f5*g0+(__int128)f6*g9_19+(__int128)f7*g8_19+(__int128)f8*g7_19+(__int128)f9*g6_19;
    __int128 h6=(__int128)f0*g6+(__int128)f1_2*g5+(__int128)f2*g4+(__int128)f3_2*g3+(__int128)f4*g2+(__int128)f5_2*g1+(__int128)f6*g0+(__int128)f7_2*g9_19+(__int128)f8*g8_19+(__int128)f9_2*g7_19;
    __int128 h7=(__int128)f0*g7+(__int128)f1*g6+(__int128)f2*g5+(__int128)f3*g4+(__int128)f4*g3+(__int128)f5*g2+(__int128)f6*g1+(__int128)f7*g0+(__int128)f8*g9_19+(__int128)f9*g8_19;
    __int128 h8=(__int128)f0*g8+(__int128)f1_2*g7+(__int128)f2*g6+(__int128)f3_2*g5+(__int128)f4*g4+(__int128)f5_2*g3+(__int128)f6*g2+(__int128)f7_2*g1+(__int128)f8*g0+(__int128)f9_2*g9_19;
    __int128 h9=(__int128)f0*g9+(__int128)f1*g8+(__int128)f2*g7+(__int128)f3*g6+(__int128)f4*g5+(__int128)f5*g4+(__int128)f6*g3+(__int128)f7*g2+(__int128)f8*g1+(__int128)f9*g0;
    __int128 c0,c1,c2,c3,c4,c5,c6,c7,c8,c9;
    c0=(h0+(1<<25))>>26;h1+=c0;h0-=c0*((__int128)1<<26);
    c4=(h4+(1<<25))>>26;h5+=c4;h4-=c4*((__int128)1<<26);
    c1=(h1+(1<<24))>>25;h2+=c1;h1-=c1*((__int128)1<<25);
    c5=(h5+(1<<24))>>25;h6+=c5;h5-=c5*((__int128)1<<25);
    c2=(h2+(1<<25))>>26;h3+=c2;h2-=c2*((__int128)1<<26);
    c6=(h6+(1<<25))>>26;h7+=c6;h6-=c6*((__int128)1<<26);
    c3=(h3+(1<<24))>>25;h4+=c3;h3-=c3*((__int128)1<<25);
    c7=(h7+(1<<24))>>25;h8+=c7;h7-=c7*((__int128)1<<25);
    c4=(h4+(1<<25))>>26;h5+=c4;h4-=c4*((__int128)1<<26);
    c8=(h8+(1<<25))>>26;h9+=c8;h8-=c8*((__int128)1<<26);
    c9=(h9+(1<<24))>>25;h0+=c9*19;h9-=c9*((__int128)1<<25);
    c0=(h0+(1<<25))>>26;h1+=c0;h0-=c0*((__int128)1<<26);
    h[0]=(int32_t)h0;h[1]=(int32_t)h1;h[2]=(int32_t)h2;h[3]=(int32_t)h3;h[4]=(int32_t)h4;
    h[5]=(int32_t)h5;h[6]=(int32_t)h6;h[7]=(int32_t)h7;h[8]=(int32_t)h8;h[9]=(int32_t)h9;
}
static void fesq(fe h,const fe f){femul(h,f,f);}
static void fesq2(fe h,const fe f){fesq(h,f);int i;for(i=0;i<10;i++)h[i]*=2;}

static void fepow22523(fe out,const fe z){
    fe t0,t1,t2;
    fesq(t0,z);fesq(t1,t0);fesq(t1,t1);femul(t1,z,t1);femul(t0,t0,t1);
    fesq(t0,t0);femul(t0,t1,t0);fesq(t1,t0);
    int i;for(i=1;i<5;i++)fesq(t1,t1);femul(t0,t1,t0);
    fesq(t1,t0);for(i=1;i<10;i++)fesq(t1,t1);femul(t1,t1,t0);
    fesq(t2,t1);for(i=1;i<20;i++)fesq(t2,t2);femul(t1,t2,t1);
    fesq(t1,t1);for(i=1;i<10;i++)fesq(t1,t1);femul(t0,t1,t0);
    fesq(t1,t0);for(i=1;i<50;i++)fesq(t1,t1);femul(t1,t1,t0);
    fesq(t2,t1);for(i=1;i<100;i++)fesq(t2,t2);femul(t1,t2,t1);
    fesq(t1,t1);for(i=1;i<50;i++)fesq(t1,t1);femul(t0,t1,t0);
    fesq(t0,t0);fesq(t0,t0);femul(out,t0,z);
}

static void feinvert(fe out,const fe z){
    fe t0,t1,t2,t3;
    fesq(t0,z);fesq(t1,t0);fesq(t1,t1);femul(t1,z,t1);femul(t0,t0,t1);
    fesq(t2,t0);femul(t2,t1,t2);fesq(t1,t2);
    int i;for(i=1;i<5;i++)fesq(t1,t1);femul(t2,t1,t2);
    fesq(t1,t2);for(i=1;i<10;i++)fesq(t1,t1);femul(t1,t1,t2);
    fesq(t3,t1);for(i=1;i<20;i++)fesq(t3,t3);femul(t1,t3,t1);
    fesq(t1,t1);for(i=1;i<10;i++)fesq(t1,t1);femul(t2,t1,t2);
    fesq(t1,t2);for(i=1;i<50;i++)fesq(t1,t1);femul(t1,t1,t2);
    fesq(t3,t1);for(i=1;i<100;i++)fesq(t3,t3);femul(t1,t3,t1);
    fesq(t1,t1);for(i=1;i<50;i++)fesq(t1,t1);femul(t1,t1,t2);
    fesq(t1,t1);for(i=1;i<5;i++)fesq(t1,t1);femul(out,t1,t0);
}

static int feisneg(const fe f){uint8_t s[32];festore(s,f);return s[0]&1;}
static int feiszero(const fe f){uint8_t s[32];festore(s,f);int i;for(i=0;i<32;i++)if(s[i])return 0;return 1;}

static const fe fed ={-10913610,13857413,-15372611,6949391,114729,-8787816,-6275908,-3247719,-18696448,-12055116};
static const fe fed2={-21827239,-5839606,-30745221,13898782,229458,15978800,-12551817,-6495438,29715968,9444199};
static const fe fesqm1={-32595792,-7943725,9377950,3500415,12389472,-272473,-25146209,2005654,326686,11406482};

/* =========================================================================
 * Group law — extended twisted Edwards coordinates
 * ======================================================================= */
typedef struct{fe X,Y,Z,T;} gep3;
typedef struct{fe YpX,YmX,Z,T2d;} gecached;

static void ge_cache(gecached *r,const gep3 *p){
    feadd(r->YpX,p->Y,p->X);fesub(r->YmX,p->Y,p->X);fecopy(r->Z,p->Z);femul(r->T2d,p->T,fed2);}

static void ge_add(gep3 *r,const gep3 *p,const gecached *q){
    fe t0;
    feadd(r->X,p->Y,p->X);fesub(r->Y,p->Y,p->X);
    femul(r->Z,r->X,q->YpX);femul(r->Y,r->Y,q->YmX);
    femul(r->T,q->T2d,p->T);femul(r->X,p->Z,q->Z);
    feadd(t0,r->X,r->X);fesub(r->X,r->Z,r->Y);feadd(r->Y,r->Z,r->Y);
    feadd(r->Z,t0,r->T);fesub(r->T,t0,r->T);
    /* p1p1 -> p3.  T3 must use the ORIGINAL p1p1 X,Y (=X1*Y1), not the
     * just-overwritten X3,Y3, so snapshot them first. */
    {fe X1,Y1;fecopy(X1,r->X);fecopy(Y1,r->Y);
     femul(r->X,X1,r->T);femul(r->Y,Y1,r->Z);femul(r->Z,r->Z,r->T);femul(r->T,X1,Y1);}
}

static void ge_dbl(gep3 *r,const gep3 *p){
    fe t0;
    fesq(r->X,p->X);fesq(r->Z,p->Y);fesq2(r->T,p->Z);
    feadd(r->Y,p->X,p->Y);fesq(t0,r->Y);
    feadd(r->Y,r->Z,r->X);fesub(r->Z,r->Z,r->X);fesub(r->X,t0,r->Y);fesub(r->T,r->T,r->Z);
    /* p1p1 -> p3.  T3 must use the ORIGINAL p1p1 X,Y (=X1*Y1), not the
     * just-overwritten X3,Y3, so snapshot them first. */
    {fe X1,Y1;fecopy(X1,r->X);fecopy(Y1,r->Y);
     femul(r->X,X1,r->T);femul(r->Y,Y1,r->Z);femul(r->Z,r->Z,r->T);femul(r->T,X1,Y1);}
}

static void ge_tobytes(uint8_t s[32],const gep3 *h){
    fe recip,x,y;feinvert(recip,h->Z);femul(x,h->X,recip);femul(y,h->Y,recip);
    festore(s,y);s[31]^=(uint8_t)(feisneg(x)<<7);
}

static int ge_frombytes(gep3 *h,const uint8_t s[32]){
    fe u,v,v3,vxx,check;
    feload(h->Y,s);fe1(h->Z);
    fesq(u,h->Y);femul(v,u,fed);fesub(u,u,h->Z);feadd(v,v,h->Z);
    fesq(v3,v);femul(v3,v3,v);fesq(h->X,v3);femul(h->X,h->X,v);femul(h->X,h->X,u);
    fepow22523(h->X,h->X);femul(h->X,h->X,v3);femul(h->X,h->X,u);
    fesq(vxx,h->X);femul(vxx,vxx,v);fesub(check,vxx,u);
    if(!feiszero(check)){feadd(check,vxx,u);if(!feiszero(check))return 0;femul(h->X,h->X,fesqm1);}
    if(feisneg(h->X)!=(s[31]>>7))feneg(h->X,h->X);
    femul(h->T,h->X,h->Y);return 1;
}

/* Base point B — canonical RFC 8032 little-endian encoding of y=4/5 with the
 * even x.  Decoded at runtime via ge_frombytes rather than hard-coding the
 * 10-limb extended coordinates: a single transcription typo in those limbs
 * silently yields a wrong (but plausible) curve point — exactly the bug that
 * previously broke every signature. */
static const uint8_t GE_BASE_BYTES[32] = {
    0x58,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,
    0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x66
};
static void ge_base(gep3 *b){ ge_frombytes(b, GE_BASE_BYTES); }

/* NOTE: ge_add() and ge_dbl() are NOT alias-safe — the first fe op writes an
 * output limb that a later op still reads.  The scalar-multiply loops must
 * therefore route both calls through a distinct temporary instead of passing
 * the accumulator/base as both source and destination. */
static void ge_scalarmult_base(gep3 *r,const uint8_t a[32]){
    gep3 neutral;fe0(neutral.X);fe1(neutral.Y);fe1(neutral.Z);fe0(neutral.T);
    *r=neutral;gep3 base;ge_base(&base);gecached c;gep3 tmp;int i;
    for(i=0;i<256;i++){
        int bit=(a[i/8]>>(i%8))&1;
        if(bit){ge_cache(&c,&base);ge_add(&tmp,r,&c);*r=tmp;}
        ge_dbl(&tmp,&base);base=tmp;
    }
}

static void ge_scalarmult(gep3 *r,const uint8_t a[32],const gep3 *P){
    gep3 neutral;fe0(neutral.X);fe1(neutral.Y);fe1(neutral.Z);fe0(neutral.T);
    *r=neutral;gep3 base=*P;gecached c;gep3 tmp;int i;
    for(i=0;i<256;i++){
        int bit=(a[i/8]>>(i%8))&1;
        if(bit){ge_cache(&c,&base);ge_add(&tmp,r,&c);*r=tmp;}
        ge_dbl(&tmp,&base);base=tmp;
    }
}

/* =========================================================================
 * Scalar arithmetic mod l
 * ======================================================================= */

/* Reduce 64-byte scalar mod l; output in s[0..31], s[32..63] zeroed */
static void sc_reduce64(uint8_t s[64]) {
    /* Extract 21-bit limbs from the 512-bit input, then fold high limbs */
    int64_t s0,s1,s2,s3,s4,s5,s6,s7,s8,s9,s10,s11;
    int64_t s12,s13,s14,s15,s16,s17,s18,s19,s20,s21,s22,s23;
    int64_t c0,c1,c2,c3,c4,c5,c6,c7,c8,c9,c10,c11,c12,c13,c14,c15,c16;

    s0  = 2097151LL&(int64_t)(s[ 0]|((int64_t)s[ 1]<<8)|((int64_t)s[ 2]<<16));
    s1  = 2097151LL&((int64_t)(s[ 2]>>5)|((int64_t)s[ 3]<<3)|((int64_t)s[ 4]<<11)|((int64_t)s[ 5]<<19));
    s2  = 2097151LL&((int64_t)(s[ 5]>>2)|((int64_t)s[ 6]<<6)|((int64_t)s[ 7]<<14));
    s3  = 2097151LL&((int64_t)(s[ 7]>>7)|((int64_t)s[ 8]<<1)|((int64_t)s[ 9]<<9)|((int64_t)s[10]<<17));
    s4  = 2097151LL&((int64_t)(s[10]>>4)|((int64_t)s[11]<<4)|((int64_t)s[12]<<12));
    s5  = 2097151LL&((int64_t)(s[12]>>1)|((int64_t)s[13]<<7)|((int64_t)s[14]<<15));
    s6  = 2097151LL&((int64_t)(s[14]>>6)|((int64_t)s[15]<<2)|((int64_t)s[16]<<10));
    s7  = 2097151LL&((int64_t)(s[16]>>3)|((int64_t)s[17]<<5)|((int64_t)s[18]<<13));
    s8  = 2097151LL&(int64_t)(s[19]|((int64_t)s[20]<<8)|((int64_t)s[21]<<16));
    s9  = 2097151LL&((int64_t)(s[21]>>5)|((int64_t)s[22]<<3)|((int64_t)s[23]<<11)|((int64_t)s[24]<<19));
    s10 = 2097151LL&((int64_t)(s[24]>>2)|((int64_t)s[25]<<6)|((int64_t)s[26]<<14));
    s11 = 2097151LL&((int64_t)(s[26]>>7)|((int64_t)s[27]<<1)|((int64_t)s[28]<<9)|((int64_t)s[29]<<17));
    s12 = 2097151LL&((int64_t)(s[29]>>4)|((int64_t)s[30]<<4)|((int64_t)s[31]<<12));
    s13 = 2097151LL&((int64_t)(s[31]>>1)|((int64_t)s[32]<<7)|((int64_t)s[33]<<15));
    s14 = 2097151LL&((int64_t)(s[33]>>6)|((int64_t)s[34]<<2)|((int64_t)s[35]<<10));
    s15 = 2097151LL&((int64_t)(s[35]>>3)|((int64_t)s[36]<<5)|((int64_t)s[37]<<13));
    s16 = 2097151LL&(int64_t)(s[38]|((int64_t)s[39]<<8)|((int64_t)s[40]<<16));
    s17 = 2097151LL&((int64_t)(s[40]>>5)|((int64_t)s[41]<<3)|((int64_t)s[42]<<11)|((int64_t)s[43]<<19));
    s18 = 2097151LL&((int64_t)(s[43]>>2)|((int64_t)s[44]<<6)|((int64_t)s[45]<<14));
    s19 = 2097151LL&((int64_t)(s[45]>>7)|((int64_t)s[46]<<1)|((int64_t)s[47]<<9)|((int64_t)s[48]<<17));
    s20 = 2097151LL&((int64_t)(s[48]>>4)|((int64_t)s[49]<<4)|((int64_t)s[50]<<12));
    s21 = 2097151LL&((int64_t)(s[50]>>1)|((int64_t)s[51]<<7)|((int64_t)s[52]<<15));
    s22 = 2097151LL&((int64_t)(s[52]>>6)|((int64_t)s[53]<<2)|((int64_t)s[54]<<10));
    s23 =            (int64_t)(s[54]>>3)|((int64_t)s[55]<<5)|((int64_t)s[56]<<13)
                   |((int64_t)s[57]<<21)|((int64_t)s[58]<<29)|((int64_t)s[59]<<37)
                   |((int64_t)s[60]<<45)|((int64_t)s[61]<<53);

    /* Fold using l = 2^252 + 27742317777372353535851937790883648493 */
#define FOLD(n) \
    s11+=s##n*666643LL;s12+=s##n*470296LL;s13+=s##n*654183LL; \
    s14-=s##n*997805LL;s15+=s##n*136657LL;s16-=s##n*683901LL;s##n=0

    FOLD(23);FOLD(22);FOLD(21);FOLD(20);FOLD(19);FOLD(18);
#undef FOLD

    c6=(s6+(1<<20))>>21;s7+=c6;s6-=c6*2097152LL;
    c8=(s8+(1<<20))>>21;s9+=c8;s8-=c8*2097152LL;
    c10=(s10+(1<<20))>>21;s11+=c10;s10-=c10*2097152LL;
    c12=(s12+(1<<20))>>21;s13+=c12;s12-=c12*2097152LL;
    c14=(s14+(1<<20))>>21;s15+=c14;s14-=c14*2097152LL;
    c16=(s16+(1<<20))>>21;s17+=c16;s16-=c16*2097152LL;
    c7=(s7+(1<<20))>>21;s8+=c7;s7-=c7*2097152LL;
    c9=(s9+(1<<20))>>21;s10+=c9;s9-=c9*2097152LL;
    c11=(s11+(1<<20))>>21;s12+=c11;s11-=c11*2097152LL;
    c13=(s13+(1<<20))>>21;s14+=c13;s13-=c13*2097152LL;
    c15=(s15+(1<<20))>>21;s16+=c15;s15-=c15*2097152LL;

#define FOLD2(n) \
    s5+=s##n*666643LL;s6+=s##n*470296LL;s7+=s##n*654183LL; \
    s8-=s##n*997805LL;s9+=s##n*136657LL;s10-=s##n*683901LL;s##n=0

    FOLD2(17);FOLD2(16);FOLD2(15);FOLD2(14);FOLD2(13);
#undef FOLD2
    s0+=s12*666643LL;s1+=s12*470296LL;s2+=s12*654183LL;
    s3-=s12*997805LL;s4+=s12*136657LL;s5-=s12*683901LL;s12=0;

    c0=(s0+(1<<20))>>21;s1+=c0;s0-=c0*2097152LL;
    c2=(s2+(1<<20))>>21;s3+=c2;s2-=c2*2097152LL;
    c4=(s4+(1<<20))>>21;s5+=c4;s4-=c4*2097152LL;
    c6=(s6+(1<<20))>>21;s7+=c6;s6-=c6*2097152LL;
    c8=(s8+(1<<20))>>21;s9+=c8;s8-=c8*2097152LL;
    c10=(s10+(1<<20))>>21;s11+=c10;s10-=c10*2097152LL;
    c1=(s1+(1<<20))>>21;s2+=c1;s1-=c1*2097152LL;
    c3=(s3+(1<<20))>>21;s4+=c3;s3-=c3*2097152LL;
    c5=(s5+(1<<20))>>21;s6+=c5;s5-=c5*2097152LL;
    c7=(s7+(1<<20))>>21;s8+=c7;s7-=c7*2097152LL;
    c9=(s9+(1<<20))>>21;s10+=c9;s9-=c9*2097152LL;
    c11=(s11+(1<<20))>>21;s12+=c11;s11-=c11*2097152LL;

    s0+=s12*666643LL;s1+=s12*470296LL;s2+=s12*654183LL;
    s3-=s12*997805LL;s4+=s12*136657LL;s5-=s12*683901LL;s12=0;

    c0=(s0+(1<<20))>>21;s1+=c0;s0-=c0*2097152LL;
    c1=(s1+(1<<20))>>21;s2+=c1;s1-=c1*2097152LL;
    c2=(s2+(1<<20))>>21;s3+=c2;s2-=c2*2097152LL;
    c3=(s3+(1<<20))>>21;s4+=c3;s3-=c3*2097152LL;
    c4=(s4+(1<<20))>>21;s5+=c4;s4-=c4*2097152LL;
    c5=(s5+(1<<20))>>21;s6+=c5;s5-=c5*2097152LL;
    c6=(s6+(1<<20))>>21;s7+=c6;s6-=c6*2097152LL;
    c7=(s7+(1<<20))>>21;s8+=c7;s7-=c7*2097152LL;
    c8=(s8+(1<<20))>>21;s9+=c8;s8-=c8*2097152LL;
    c9=(s9+(1<<20))>>21;s10+=c9;s9-=c9*2097152LL;
    c10=(s10+(1<<20))>>21;s11+=c10;s10-=c10*2097152LL;

    s[0]=(uint8_t)s0;s[1]=(uint8_t)(s0>>8);s[2]=(uint8_t)(s0>>16|s1<<5);
    s[3]=(uint8_t)(s1>>3);s[4]=(uint8_t)(s1>>11);s[5]=(uint8_t)(s1>>19|s2<<2);
    s[6]=(uint8_t)(s2>>6);s[7]=(uint8_t)(s2>>14|s3<<7);
    s[8]=(uint8_t)(s3>>1);s[9]=(uint8_t)(s3>>9);s[10]=(uint8_t)(s3>>17|s4<<4);
    s[11]=(uint8_t)(s4>>4);s[12]=(uint8_t)(s4>>12);s[13]=(uint8_t)(s4>>20|s5<<1);
    s[14]=(uint8_t)(s5>>7);s[15]=(uint8_t)(s5>>15|s6<<6);
    s[16]=(uint8_t)(s6>>2);s[17]=(uint8_t)(s6>>10);s[18]=(uint8_t)(s6>>18|s7<<3);
    s[19]=(uint8_t)(s7>>5);s[20]=(uint8_t)(s7>>13);
    s[21]=(uint8_t)(s8>>0);s[22]=(uint8_t)(s8>>8);s[23]=(uint8_t)(s8>>16|s9<<5);
    s[24]=(uint8_t)(s9>>3);s[25]=(uint8_t)(s9>>11);s[26]=(uint8_t)(s9>>19|s10<<2);
    s[27]=(uint8_t)(s10>>6);s[28]=(uint8_t)(s10>>14|s11<<7);
    s[29]=(uint8_t)(s11>>1);s[30]=(uint8_t)(s11>>9);s[31]=(uint8_t)(s11>>17);
    /* Zero upper half */
    memset(s+32, 0, 32);
}

/* sc_muladd: r[32] = (a * b + c) mod l
 * All inputs/outputs are 32 bytes.  We compute the full 64-byte product
 * then add c, then reduce.                                              */
static void sc_muladd(uint8_t r[32],
                      const uint8_t a[32], const uint8_t b[32],
                      const uint8_t c[32]) {
    /* Use the slow but correct approach: big integer multiply, then reduce */
    /* Interpret a, b as 256-bit little-endian integers */
    /* Product is 512 bits; we store in a 64-byte buffer */
    uint8_t ab[64];
    memset(ab, 0, sizeof(ab));
    int i, j;
    for (i = 0; i < 32; i++) {
        uint16_t carry = 0;
        for (j = 0; j < 32; j++) {
            uint32_t t = (uint32_t)ab[i+j] + (uint32_t)a[i] * (uint32_t)b[j] + carry;
            ab[i+j] = (uint8_t)t;
            carry = (uint16_t)(t >> 8);
        }
        /* propagate remaining carry */
        for (; carry && i+j < 64; j++) {
            uint32_t t = ab[i+j] + carry;
            ab[i+j] = (uint8_t)t;
            carry = (uint16_t)(t >> 8);
        }
    }
    /* Add c to ab (c is only 32 bytes) */
    uint16_t carry = 0;
    for (i = 0; i < 32; i++) {
        uint32_t t = ab[i] + c[i] + carry;
        ab[i] = (uint8_t)t;
        carry = (uint16_t)(t >> 8);
    }
    for (; carry && i < 64; i++) {
        uint32_t t = ab[i] + carry;
        ab[i] = (uint8_t)t;
        carry = (uint16_t)(t >> 8);
    }
    /* Reduce mod l */
    sc_reduce64(ab);
    memcpy(r, ab, 32);
}

/* =========================================================================
 * Public API
 * ======================================================================= */

static int sp_rng(uint8_t *out, size_t n) {
#ifdef _WIN32
    NTSTATUS st = BCryptGenRandom(NULL, (PUCHAR)out, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    return (st == 0);
#else
    FILE *f = fopen("/dev/urandom", "rb");
    if (!f) return 0;
    int ok = (fread(out, 1, n, f) == (size_t)n);
    fclose(f);
    return ok;
#endif
}

int ed25519_keygen(uint8_t pk[32], uint8_t sk[64]) {
    uint8_t seed[32];
    if (!sp_rng(seed, 32)) return 0;
    uint8_t h[64];
    sha512_of(seed, 32, h);
    h[0]  &= 248; h[31] &= 127; h[31] |= 64;
    gep3 A;
    ge_scalarmult_base(&A, h);
    ge_tobytes(pk, &A);
    memcpy(sk, seed, 32);
    memcpy(sk+32, pk, 32);
    return 1;
}

void ed25519_sign(uint8_t sig[64], const uint8_t *msg, size_t mlen, const uint8_t sk[64]) {
    uint8_t h[64];
    sha512_of(sk, 32, h);
    h[0] &= 248; h[31] &= 127; h[31] |= 64;
    /* nonce r = H(h[32..63] || msg) */
    uint8_t r_hash[64];
    sha512_cat2(h+32, 32, msg, mlen, r_hash);
    sc_reduce64(r_hash);
    gep3 R;
    ge_scalarmult_base(&R, r_hash);
    ge_tobytes(sig, &R);          /* sig[0..31] = R encoded */
    /* k = H(R || pk || msg) */
    uint8_t k[64];
    sha512_cat3(sig, 32, sk+32, 32, msg, mlen, k);
    sc_reduce64(k);
    /* S = (r + k * a) mod l  →  sig[32..63] */
    sc_muladd(sig+32, k, h, r_hash);
}

int ed25519_verify(const uint8_t sig[64], const uint8_t *msg, size_t mlen, const uint8_t pk[32]) {
    /* Reject non-canonical S (S must be < l) */
    static const uint8_t L[32] = {
        0xed,0xd3,0xf5,0x5c,0x1a,0x63,0x12,0x58,
        0xd6,0x9c,0xf7,0xa2,0xde,0xf9,0xde,0x14,
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x10
    };
    int i;
    for (i = 31; i >= 0; i--) {
        if (sig[32+i] < L[i]) break;
        if (sig[32+i] > L[i]) return 0;
    }
    gep3 A;
    if (!ge_frombytes(&A, pk)) return 0;
    feneg(A.X, A.X); feneg(A.T, A.T);  /* negate A */
    /* k = H(R || pk || msg) */
    uint8_t k[64];
    sha512_cat3(sig, 32, pk, 32, msg, mlen, k);
    sc_reduce64(k);
    /* check_R = s*B + (-k)*A = s*B - k*A */
    gep3 sB, kA, check_pt;
    ge_scalarmult_base(&sB, sig+32);
    ge_scalarmult(&kA, k, &A);
    gecached kAc;
    ge_cache(&kAc, &kA);
    ge_add(&check_pt, &sB, &kAc);
    uint8_t check[32];
    ge_tobytes(check, &check_pt);
    /* Constant-time compare */
    unsigned diff = 0;
    for (i = 0; i < 32; i++) diff |= check[i] ^ sig[i];
    return (diff == 0);
}
