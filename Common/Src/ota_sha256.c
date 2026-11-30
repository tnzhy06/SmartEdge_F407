/**
 * @file    ota_sha256.c
 * @brief   OTA 共享纯 C11 SHA-256 流式摘要算法实现（严格遵循 FIPS 180-4）
 * @date    2026-11-30
 * @note    采用 16 字环形消息扩展窗口，压缩单帧栈开销约 192 字节，无堆分配、无外部依赖；
 *          供 Bootloader 校验 Slot A/B 镜像及 App 校验以太网/TF 卡固件包共享使用
 */

#include "ota_sha256.h"
#include <string.h>

/** @brief 32 位循环右移辅助内联函数 */
static inline uint32_t Rotr32(uint32_t value, uint32_t shift)
{
  return (value >> shift) | (value << (32U - shift));
}

/** @brief 从大端字节序读取 32 位无符号整数 */
static uint32_t LoadBe32(const uint8_t *src)
{
  return ((uint32_t)src[0] << 24) | ((uint32_t)src[1] << 16) | ((uint32_t)src[2] << 8) |
         (uint32_t)src[3];
}

/** @brief 将 32 位无符号整数以大端字节序写入目标缓冲 */
static void StoreBe32(uint8_t *dst, uint32_t value)
{
  dst[0] = (uint8_t)((value >> 24) & 0xFFUL);
  dst[1] = (uint8_t)((value >> 16) & 0xFFUL);
  dst[2] = (uint8_t)((value >> 8) & 0xFFUL);
  dst[3] = (uint8_t)(value & 0xFFUL);
}

/**
 * @brief  获取 FIPS 180-4 第 round 轮（0..63）常数 K_t（前 64 个质数立方根小数部分前 32 位）
 * @param[in] round 轮次索引（0..63）
 * @return uint32_t 对应轮常数
 */
static uint32_t GetRoundConst(uint32_t round)
{
  /* 按 4 轮一组排布并附对应质数编号，遵循项目 100 列排版规范 */
  static const uint32_t s_k_table[64] = {
    /* p0..p3: 2, 3, 5, 7 */
    0x428A2F98UL, 0x71374491UL, 0xB5C0FBCFUL, 0xE9B5DBA5UL,
    /* p4..p7: 11, 13, 17, 19 */
    0x3956C25BUL, 0x59F111F1UL, 0x923F82A4UL, 0xAB1C5ED5UL,
    /* p8..p11: 23, 29, 31, 37 */
    0xD807AA98UL, 0x12835B01UL, 0x243185BEUL, 0x550C7DC3UL,
    /* p12..p15: 41, 43, 47, 53 */
    0x72BE5D74UL, 0x80DEB1FEUL, 0x9BDC06A7UL, 0xC19BF174UL,
    /* p16..p19: 59, 61, 67, 71 */
    0xE49B69C1UL, 0xEFBE4786UL, 0x0FC19DC6UL, 0x240CA1CCUL,
    /* p20..p23: 73, 79, 83, 89 */
    0x2DE92C6FUL, 0x4A7484AAUL, 0x5CB0A9DCUL, 0x76F988DAUL,
    /* p24..p27: 97, 101, 103, 107 */
    0x983E5152UL, 0xA831C66DUL, 0xB00327C8UL, 0xBF597FC7UL,
    /* p28..p31: 109, 113, 127, 131 */
    0xC6E00BF3UL, 0xD5A79147UL, 0x06CA6351UL, 0x14292967UL,
    /* p32..p35: 137, 139, 149, 151 */
    0x27B70A85UL, 0x2E1B2138UL, 0x4D2C6DFCUL, 0x53380D13UL,
    /* p36..p39: 157, 163, 167, 173 */
    0x650A7354UL, 0x766A0ABBUL, 0x81C2C92EUL, 0x92722C85UL,
    /* p40..p43: 179, 181, 191, 193 */
    0xA2BFE8A1UL, 0xA81A664BUL, 0xC24B8B70UL, 0xC76C51A3UL,
    /* p44..p47: 197, 199, 211, 223 */
    0xD192E819UL, 0xD6990624UL, 0xF40E3585UL, 0x106AA070UL,
    /* p48..p51: 227, 229, 233, 239 */
    0x19A4C116UL, 0x1E376C08UL, 0x2748774CUL, 0x34B0BCB5UL,
    /* p52..p55: 241, 251, 257, 263 */
    0x391C0CB3UL, 0x4ED8AA4AUL, 0x5B9CCA4FUL, 0x682E6FF3UL,
    /* p56..p59: 269, 271, 277, 281 */
    0x748F82EEUL, 0x78A5636FUL, 0x84C87814UL, 0x8CC70208UL,
    /* p60..p63: 283, 293, 307, 311 */
    0x90BEFFFAUL, 0xA4506CEBUL, 0xBEF9A3F7UL, 0xC67178F2UL,
  };
  return s_k_table[round & 63U];
}

/**
 * @brief  压缩单个 64 字节消息分组并更新上下文哈希状态
 * @param[in,out] ctx   SHA-256 上下文指针
 * @param[in]     block 64 字节输入分组
 */
static void CompressBlock(OtaSha256Ctx_t *ctx, const uint8_t block[64])
{
  uint32_t w[16];
  uint32_t reg_a = ctx->state[0];
  uint32_t reg_b = ctx->state[1];
  uint32_t reg_c = ctx->state[2];
  uint32_t reg_d = ctx->state[3];
  uint32_t reg_e = ctx->state[4];
  uint32_t reg_f = ctx->state[5];
  uint32_t reg_g = ctx->state[6];
  uint32_t reg_h = ctx->state[7];

  for (uint32_t i = 0U; i < 16U; i++)
  {
    w[i] = LoadBe32(block + (i * 4U));
  }

  /* 64 轮主压缩循环：第 16..63 轮在 16 字环形窗口内原地扩展 W[t]，降低栈深 */
  for (uint32_t round = 0U; round < 64U; round++)
  {
    uint32_t msg_word;
    uint32_t sum1;
    uint32_t choose;
    uint32_t temp1;
    uint32_t sum0;
    uint32_t majority;
    uint32_t temp2;

    if (round < 16U)
    {
      msg_word = w[round];
    }
    else
    {
      uint32_t wm15 = w[(round - 15U) & 15U];
      uint32_t wm2 = w[(round - 2U) & 15U];
      uint32_t sigma0 = Rotr32(wm15, 7U) ^ Rotr32(wm15, 18U) ^ (wm15 >> 3);
      uint32_t sigma1 = Rotr32(wm2, 17U) ^ Rotr32(wm2, 19U) ^ (wm2 >> 10);

      msg_word = w[(round - 16U) & 15U] + sigma0 + w[(round - 7U) & 15U] + sigma1;
      w[round & 15U] = msg_word;
    }

    sum1 = Rotr32(reg_e, 6U) ^ Rotr32(reg_e, 11U) ^ Rotr32(reg_e, 25U);
    choose = (reg_e & reg_f) ^ ((~reg_e) & reg_g);
    temp1 = reg_h + sum1 + choose + GetRoundConst(round) + msg_word;

    sum0 = Rotr32(reg_a, 2U) ^ Rotr32(reg_a, 13U) ^ Rotr32(reg_a, 22U);
    majority = (reg_a & reg_b) ^ (reg_a & reg_c) ^ (reg_b & reg_c);
    temp2 = sum0 + majority;

    reg_h = reg_g;
    reg_g = reg_f;
    reg_f = reg_e;
    reg_e = reg_d + temp1;
    reg_d = reg_c;
    reg_c = reg_b;
    reg_b = reg_a;
    reg_a = temp1 + temp2;
  }

  ctx->state[0] += reg_a;
  ctx->state[1] += reg_b;
  ctx->state[2] += reg_c;
  ctx->state[3] += reg_d;
  ctx->state[4] += reg_e;
  ctx->state[5] += reg_f;
  ctx->state[6] += reg_g;
  ctx->state[7] += reg_h;
}

void OtaSha256_Init(OtaSha256Ctx_t *ctx)
{
  if (ctx == NULL)
  {
    return;
  }

  /* FIPS 180-4 初始向量：前 8 个质数（2..19）平方根小数部分前 32 位 */
  ctx->state[0] = 0x6A09E667UL;
  ctx->state[1] = 0xBB67AE85UL;
  ctx->state[2] = 0x3C6EF372UL;
  ctx->state[3] = 0xA54FF53AUL;
  ctx->state[4] = 0x510E527FUL;
  ctx->state[5] = 0x9B05688CUL;
  ctx->state[6] = 0x1F83D9ABUL;
  ctx->state[7] = 0x5BE0CD19UL;
  ctx->bit_len = 0ULL;
  ctx->buf_len = 0UL;
}

void OtaSha256_Update(OtaSha256Ctx_t *ctx, const uint8_t *data, size_t len)
{
  size_t offset = 0U;

  if ((ctx == NULL) || (data == NULL) || (len == 0U))
  {
    return;
  }

  ctx->bit_len += (uint64_t)len * 8ULL;

  /* 先补满残留分组缓存 */
  if (ctx->buf_len > 0UL)
  {
    size_t need = 64U - (size_t)ctx->buf_len;
    size_t take = (len < need) ? len : need;

    memcpy(ctx->buf + ctx->buf_len, data, take);
    ctx->buf_len += (uint32_t)take;
    offset += take;

    if (ctx->buf_len == 64UL)
    {
      CompressBlock(ctx, ctx->buf);
      ctx->buf_len = 0UL;
    }
  }

  /* 连续整块直接原地压缩，避免额外拷贝 */
  while ((len - offset) >= 64U)
  {
    CompressBlock(ctx, data + offset);
    offset += 64U;
  }

  /* 剩余不足 64 字节的数据留存至下次 Update 或 Final */
  if (offset < len)
  {
    size_t rem = len - offset;
    memcpy(ctx->buf, data + offset, rem);
    ctx->buf_len = (uint32_t)rem;
  }
}

void OtaSha256_Final(OtaSha256Ctx_t *ctx, uint8_t digest[OTA_SHA256_DIGEST_SIZE])
{
  uint64_t total_bits;

  if ((ctx == NULL) || (digest == NULL))
  {
    return;
  }

  total_bits = ctx->bit_len;

  /* 追加 0x80 结束比特；若剩余空间不足 8 字节长度域则先补零并压缩一块 */
  ctx->buf[ctx->buf_len++] = 0x80U;
  if (ctx->buf_len > 56UL)
  {
    memset(ctx->buf + ctx->buf_len, 0, 64U - (size_t)ctx->buf_len);
    CompressBlock(ctx, ctx->buf);
    ctx->buf_len = 0UL;
  }

  memset(ctx->buf + ctx->buf_len, 0, 56U - (size_t)ctx->buf_len);
  StoreBe32(ctx->buf + 56U, (uint32_t)(total_bits >> 32));
  StoreBe32(ctx->buf + 60U, (uint32_t)(total_bits & 0xFFFFFFFFUL));
  CompressBlock(ctx, ctx->buf);

  for (uint32_t i = 0U; i < 8U; i++)
  {
    StoreBe32(digest + (i * 4U), ctx->state[i]);
  }
}

void OtaSha256_Calc(const uint8_t *data, size_t len, uint8_t digest[OTA_SHA256_DIGEST_SIZE])
{
  OtaSha256Ctx_t ctx;

  if (digest == NULL)
  {
    return;
  }

  OtaSha256_Init(&ctx);
  OtaSha256_Update(&ctx, data, len);
  OtaSha256_Final(&ctx, digest);
}
