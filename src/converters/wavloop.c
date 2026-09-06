/* MegaZeux
 *
 * Copyright (C) 2026 Alice Rowan <petrifiedrowan@gmail.com>
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of
 * the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WAV_FOURCC(a,b,c,d) (((uint32_t)(d) << 24) | ((c) << 16) | ((b) << 8) | (a))
#define WAV_PAD(x)          (((x) + 1) & ~1)

#define WAV_ERR(...) do { \
  fprintf(stderr, "" __VA_ARGS__); \
  fflush(stderr); \
} while(0)

struct wave_fmt
{
  uint16_t fmt;
  uint16_t channels;
  uint32_t rate;
  uint32_t bytes_per_sample;
  uint16_t bytes_per_frame;
  uint16_t sample_bits;
};

struct wave_smpl_loop
{
  uint32_t cue_point_id;
  uint32_t type;             /* 0 = forward; 1 = ping-pong; 2 = reverse(?) */
  uint32_t frame_loop_start;
  uint32_t frame_loop_end;   /* INCLUSIVE! */
  uint32_t fraction;         /* 0 = none */
  uint32_t play_count;       /* 0 = infinite loop */
};

struct wave_smpl
{
  uint32_t manufacturer;
  uint32_t product;
  uint32_t sample_period_ns;
  uint32_t midi_unity_note;
  uint32_t midi_pitch_fraction;
  uint32_t smpte_format;
  uint32_t smpte_offset;
  uint32_t num_loops;
  uint32_t sampler_data_length;

  /* TODO: maybe support adding one or overwriting one instead of replacing all? */
  struct wave_smpl_loop loop;
};

static inline uint32_t read_u32le(const uint8_t *data)
{
  return ((uint32_t)data[3] << 24) | (data[2] << 16) | (data[1] << 8) | data[0];
}

static inline uint32_t read_u16le(const uint8_t *data)
{
  return (data[1] << 8) | data[0];
}

static inline void write_u32le(uint32_t val, uint8_t *data)
{
  data[0] = (uint8_t)val;
  data[1] = (uint8_t)(val >> 8);
  data[2] = (uint8_t)(val >> 16);
  data[3] = (uint8_t)(val >> 24);
}

static int read_header(uint32_t *len, FILE *in)
{
  uint8_t buf[12];
  if(fread(buf, 1, 12, in) < 12)
    return -1;

  if(read_u32le(buf + 0) != WAV_FOURCC('R','I','F','F'))
    return false;
  if(read_u32le(buf + 8) != WAV_FOURCC('W','A','V','E'))
    return false;

  *len = read_u32le(buf + 4);
  return 0;
}

static int write_header(uint32_t len, FILE *out)
{
  char buf[13] = "RIFFxxxxWAVE";
  write_u32le(len, (uint8_t *)buf + 4);
  if(fwrite(buf, 1, 12, out) < 12)
    return -1;
  return 0;
}

static int get_chunk(uint32_t *tag, uint32_t *len, FILE *in)
{
  uint8_t buf[8];
  if(fread(buf, 1, 8, in) < 8)
    return -1;

  *tag = read_u32le(buf + 0);
  *len = read_u32le(buf + 4);
  return 0;
}

static int skip_chunk(uint32_t len, FILE *in)
{
  int64_t skip = WAV_PAD((int64_t)len);
  if(skip >= LONG_MAX)
    return -1;
  if(fseek(in, (long)skip, SEEK_CUR) < 0)
    return -1;

  return 0;
}

static int copy_chunk(uint32_t tag, uint32_t len, FILE *out, FILE *in)
{
  uint8_t buf[4096];
  uint32_t left = len;

  write_u32le(tag, buf + 0);
  write_u32le(len, buf + 4);
  if(fwrite(buf, 1, 8, out) < 8)
    return -1;

  while(left > 0)
  {
    unsigned sz = left > sizeof(buf) ? sizeof(buf) : left;
    left -= sz;

    if(fread(buf, 1, sz, in) < sz)
      return -1;
    if(fwrite(buf, 1, sz, out) < sz)
      return -1;
  }
  if(WAV_PAD((uint64_t)len) != len)
    fputc(fgetc(in), out);

  return 0;
}

static int read_fmt(struct wave_fmt *dest, uint32_t len, FILE *in)
{
  uint8_t buf[16];
  if(len < 16)
  {
    WAV_ERR("Invalid fmt chunk < 16 bytes: %" PRIu32 "\n", len);
    return -1;
  }
  if(fread(buf, 1, 16, in) < 16)
  {
    WAV_ERR("Read error in fmt chunk\n");
    return -1;
  }
  if(len > 16 && skip_chunk(len - 16, in) < 0)
  {
    WAV_ERR("Seek error in fmt chunk\n");
    return -1;
  }

  dest->fmt              = read_u16le(buf + 0);
  dest->channels         = read_u16le(buf + 2);
  dest->rate             = read_u32le(buf + 4);
  dest->bytes_per_sample = read_u32le(buf + 8);
  dest->bytes_per_frame  = read_u16le(buf + 12);
  dest->sample_bits      = read_u16le(buf + 14);

  /* This is the only field this utility relies on, leave the rest as-is. */
  if(dest->rate == 0)
  {
    WAV_ERR("Invalid .WAV sample rate of 0!\n");
    return -1;
  }
  return 0;
}

static uint32_t smpl_length(const struct wave_smpl *src)
{
  return 36 + 24 * src->num_loops + src->sampler_data_length;
}

static int read_smpl(struct wave_smpl *dest, uint32_t len, FILE *in)
{
  uint8_t buf[36];
  if(len < 36)
  {
    WAV_ERR("Invalid smpl chunk < 36 bytes: %" PRIu32 "\n", len);
    return -1;
  }
  if(fread(buf, 1, 36, in) < 36)
  {
    WAV_ERR("Read error in smpl chunk\n");
    return -1;
  }
  if(len > 36 && skip_chunk(len - 36, in) < 0)
  {
    WAV_ERR("Seek error in smpl chunk\n");
    return -1;
  }

  /* Don't actually care about most of this, but it needs to be preserved
   * when rewriting the smpl chunk.
   *
   * The original loops and sampler data will be discarded.
   */
  dest->manufacturer        = read_u32le(buf + 0);
  dest->product             = read_u32le(buf + 4);
  dest->sample_period_ns    = read_u32le(buf + 8);
  dest->midi_unity_note     = read_u32le(buf + 12);
  dest->midi_pitch_fraction = read_u32le(buf + 16);
  dest->smpte_format        = read_u32le(buf + 20);
  dest->smpte_offset        = read_u32le(buf + 24);
  dest->num_loops           = read_u32le(buf + 28);
  dest->sampler_data_length = read_u32le(buf + 32);
  return 0;
}

static int write_smpl(const struct wave_smpl *src, FILE *out)
{
  uint8_t buf[36];
  uint32_t i;

  write_u32le(WAV_FOURCC('s','m','p','l'), buf + 0);
  write_u32le(smpl_length(src),            buf + 4);
  if(fwrite(buf, 1, 8, out) < 8)
  {
    WAV_ERR("write error in smpl chunk header\n");
    return -1;
  }

  write_u32le(src->manufacturer,        buf + 0);
  write_u32le(src->product,             buf + 4);
  write_u32le(src->sample_period_ns,    buf + 8);
  write_u32le(src->midi_unity_note,     buf + 12);
  write_u32le(src->midi_pitch_fraction, buf + 16);
  write_u32le(src->smpte_format,        buf + 20);
  write_u32le(src->smpte_offset,        buf + 24);
  write_u32le(src->num_loops,           buf + 28);
  write_u32le(src->sampler_data_length, buf + 32);
  if(fwrite(buf, 1, 36, out) < 36)
  {
    WAV_ERR("write error in smpl chunk body\n");
    return -1;
  }

  for(i = 0; i < src->num_loops; i++)
  {
    write_u32le(src->loop.cue_point_id,     buf + 0);
    write_u32le(src->loop.type,             buf + 4);
    write_u32le(src->loop.frame_loop_start, buf + 8);
    write_u32le(src->loop.frame_loop_end,   buf + 12);
    write_u32le(src->loop.fraction,         buf + 16);
    write_u32le(src->loop.play_count,       buf + 20);
    if(fwrite(buf, 1, 24, out) < 24)
    {
      WAV_ERR("write error in smpl chunk loop %" PRIu32 "\n", i);
      return -1;
    }
  }
  return 0;
}

#ifdef LIBFUZZER_FRONTEND
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	/* TODO: not implemented */
	return -1;
}
#define main _main
static __attribute__((unused))
#endif

int main(int argc, char *argv[])
{
  struct wave_fmt fmt;
  struct wave_smpl smpl;
  uint32_t chunk_tag;
  uint32_t chunk_len;
  uint32_t old_length = 0;
  uint64_t old_smpl_length = 0;
  uint64_t new_length;
  uint64_t new_smpl_length = 0;
  bool has_fmt = false;
  bool has_data = false;
  bool has_smpl = false;

  FILE *in;
  FILE *out = NULL;
  const char *in_filename;
  const char *out_filename;
  uint64_t frame_start = 0;
  uint64_t frame_end = 0;

  if(argc != 3 && argc != 5)
  {
    WAV_ERR(
      "Usage: %s infile.wav outfile.wav [start_frame_# end_frame_#]\n\n"

      "  Make a copy of infile.wav with the smpl chunk replaced.\n"
      "  If no start/end frame are provided, or if both are 0, the\n"
      "  loop will be disabled. The provided end frame is NOT inclusive;\n"
      "  if '0 500' is provided, the WAV will loop frames 0 to 499.\n"
      "  In other words, start_frame + loop length = end_frame.\n\n"

      "  The start and end frames may be provided in any numeric base.\n"
      "  If the arguments are invalid, no file will be written.\n\n",
      argv[0]
    );
    return 1;
  }
  in_filename = argv[1];
  out_filename = argv[2];

  if(argc > 3)
  {
    frame_start = strtoul(argv[3], NULL, 0);
    frame_end = strtoul(argv[4], NULL, 0);

    if(frame_start > UINT32_MAX)
    {
      WAV_ERR("Invalid frame start > UINT32_MAX: %" PRIu64 "\n", frame_start);
      return 1;
    }
    if(frame_end > UINT32_MAX)
    {
      WAV_ERR("Invalid frame end > UINT32_MAX: %" PRIu64 "\n", frame_end);
      return 1;
    }
    if((frame_start || frame_end) && frame_start >= frame_end)
    {
      WAV_ERR("Invalid frame start >= frame end: %" PRIu64 " > %" PRIu64 "\n",
       frame_start, frame_end);
      return 1;
    }
  }

  in = fopen(in_filename, "rb");
  if(!in)
  {
    WAV_ERR("Failed to open input file '%s'\n", in_filename);
    return 1;
  }
  if(read_header(&old_length, in) < 0)
  {
    WAV_ERR("Input file '%s' is not a .WAV\n", in_filename);
    goto err;
  }

  memset(&smpl, 0, sizeof(smpl));

  while(get_chunk(&chunk_tag, &chunk_len, in) == 0)
  {
    switch(chunk_tag)
    {
    case WAV_FOURCC('f','m','t',' '):
      if(read_fmt(&fmt, chunk_len, in) < 0)
        goto err;
      has_fmt = true;
      break;

    case WAV_FOURCC('d','a','t','a'):
      if(!has_fmt)
      {
        WAV_ERR("Invalid data chunk preceding fmt chunk\n");
        goto err;
      }
      has_data = true;
      break;

    case WAV_FOURCC('s','m','p','l'):
      if(read_smpl(&smpl, chunk_len, in) < 0)
        goto err;
      old_smpl_length = (uint64_t)chunk_len + 8;
      has_smpl = true;
      break;

    default:
      if(skip_chunk(chunk_len, in) < 0)
        goto err;
      break;
    }
  }
  if(!has_fmt || !has_data)
    goto err;

  /* Add or overwrite loop(s) with new loop */
  if(frame_end != 0)
  {
    smpl.num_loops = 1;
    smpl.loop.frame_loop_start = frame_start;
    smpl.loop.frame_loop_end = frame_end - 1; /* WAV spec: store the end point inclusively */
  }

  /* Disable all smpl loops if there is an old smpl chunk */
  if(has_smpl && frame_end == 0)
    smpl.num_loops = 0;

  /* If a new smpl chunk is being added, calculate the sample period.
   * Otherwise, it's fine to reuse the old one. */
  if(!has_smpl && frame_end != 0)
    smpl.sample_period_ns = 1000000000 / fmt.rate;

  /* Extra sampler data not supported */
  smpl.sampler_data_length = 0;

  if(has_smpl || frame_end != 0)
    new_smpl_length = (uint64_t)smpl_length(&smpl) + 8;

  new_length = (uint64_t)old_length + new_smpl_length - old_smpl_length;
  if(new_length > UINT32_MAX)
    goto err;

  out = fopen(out_filename, "wb");
  if(!out)
  {
    WAV_ERR("Failed to open output file '%s' for write\n", out_filename);
    goto err;
  }
  if(write_header(new_length, out) < 0)
  {
    WAV_ERR("Failed to write WAV header\n");
    goto err;
  }

  if(fseek(in, 12, SEEK_SET) < 0)
  {
    WAV_ERR("seek error\n");
    goto err;
  }
  while(get_chunk(&chunk_tag, &chunk_len, in) == 0)
  {
    switch(chunk_tag)
    {
    case WAV_FOURCC('s','m','p','l'):
      if(skip_chunk(chunk_len, in) < 0)
        goto err;
      break;

    default:
      if(copy_chunk(chunk_tag, chunk_len, out, in) < 0)
        goto err;
      break;
    }
  }
  if(has_smpl || frame_end != 0)
    if(write_smpl(&smpl, out) < 0)
      goto err;

  fclose(in);
  fclose(out);
  return 0;

err:
  if(out)
    fclose(out);
  fclose(in);
  return 1;
}
