/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2021 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 *
 * Frame-drop fixes ported from Xenia Canary and Xenia Edge (BSD-3-Clause, Herman S.); see the
 * comments marked with their commit ids.
 */

/*
 * Derived from https://github.com/koolkdev/libertyv/blob/master/libav_wrapper/xma2dec.c
 */

#include <algorithm>
#include <cmath>
#include <cstring>

#include "kernel/xma/context.h"
#include "kernel/xma/decoder.h"
#include "kernel/xma/packet.h"
#include <rex/platform/perf.h>
#include <rex/logging/log_category.h>
#include <rex/math.h>
#include <rex/platform.h>
#include <rex/memory/stream.h>
#include <rex/platform/sync.h>

#include <simde/x86/ssse3.h>

extern "C" {
#include "libavcodec/avcodec.h"
#include "libavutil/error.h"
}  // extern "C"

namespace rex::kernel {

const u32 XMAContext::kBitsPerPacketHeader;
const u32 XMAContext::kOutputMaxSizeBytes;

XMAContext::XMAContext()
    : work_completion_event_(rex::platform::Event::CreateAutoResetEvent(false)) {}

XMAContext::~XMAContext() {
  if (av_packet_) {
    av_packet_free(&av_packet_);
  }
  if (av_context_) {
    avcodec_free_context(&av_context_);
  }
  if (av_frame_) {
    av_frame_free(&av_frame_);
  }
  if (mp3_context_) {
    avcodec_free_context(&mp3_context_);
  }
  if (mp3_frame_) {
    av_frame_free(&mp3_frame_);
  }
  if (mp3_packet_) {
    av_packet_free(&mp3_packet_);
  }
}

int XMAContext::Setup(u32 id, kernel::GuestAddressSpace* memory, u32 guest_ptr) {
  id_ = id;
  memory_ = memory;
  guest_ptr_ = guest_ptr;

  av_packet_ = av_packet_alloc();
  REX_ASSERT(av_packet_ != nullptr);
  av_packet_->buf = av_buffer_alloc(128 * 1024);

  av_codec_ = avcodec_find_decoder(AV_CODEC_ID_XMAFRAMES);
  if (!av_codec_) {
    REXAPU_FAIL(1, "XMAContext {}: Codec not found", id);
  }

  av_context_ = avcodec_alloc_context3(av_codec_);
  if (!av_context_) {
    REXAPU_FAIL(1, "XMAContext {}: Couldn't allocate context", id);
  }

  av_context_->channels = 0;
  av_context_->sample_rate = 0;

  av_frame_ = av_frame_alloc();
  if (!av_frame_) {
    REXAPU_FAIL(1, "XMAContext {}: Couldn't allocate frame", id);
  }

  return 0;
}

bool XMAContext::Work() {
  if (!IsAllocated() || !IsEnabled()) {
    return false;
  }

  std::lock_guard<std::mutex> lock(lock_);
  SetEnabled(false);

  auto context_ptr = GetAddressSpace()->TranslateVirtual(GetGuestPtr());
  XMA_CONTEXT_DATA data(context_ptr);
  const XMA_CONTEXT_DATA initial_data = data;

  if (!data.output_buffer_valid) {
    return true;
  }

  memory::RingBuffer output_rb = PrepareOutputRingBuffer(&data);

  if (data.IsConsumeOnlyContext()) {
    if (current_frame_remaining_subframes_ == 0) {
      return true;
    }
    Consume(&output_rb, &data);
    data.output_buffer_write_offset = output_rb.GetWriteOffset() / kOutputBytesPerBlock;
    StoreContextMerged(data, initial_data, context_ptr);
    return true;
  }

  const u32 subframe_decode_count_min = std::max(static_cast<u32>(1), data.subframe_decode_count);
  const i32 minimum_subframe_decode_count =
      static_cast<i32>(subframe_decode_count_min) + data.output_buffer_padding;

  if (minimum_subframe_decode_count > remaining_subframe_blocks_in_output_buffer_) {
    StoreContextMerged(data, initial_data, context_ptr);
    return true;
  }

  bool wrote_any = false;
  while (remaining_subframe_blocks_in_output_buffer_ >= minimum_subframe_decode_count) {
    const u32 pre_decode_offset = data.input_buffer_read_offset;
    const u8 pre_remaining_subframes = current_frame_remaining_subframes_;
    const u32 pre_pcm_progress = pcm_progress_;

    Decode(&data);
    wrote_any |= (Consume(&output_rb, &data) > 0);

    if ((!data.IsAnyInputBufferValid() && current_frame_remaining_subframes_ == 0) ||
        data.error_status == 4) {
      break;
    } else if (data.IsAnyInputBufferValid() && pre_remaining_subframes == 0 &&
               data.input_buffer_read_offset == pre_decode_offset &&
               current_frame_remaining_subframes_ == 0 && pcm_progress_ == pre_pcm_progress) {
      break;
    }
  }

  data.output_buffer_write_offset = output_rb.GetWriteOffset() / kOutputBytesPerBlock;

  if (wrote_any && output_rb.IsEmpty()) {
    data.output_buffer_valid = 0;
  }

  StoreContextMerged(data, initial_data, context_ptr);
  return true;
}

void XMAContext::Enable() {
  std::lock_guard<std::mutex> lock(lock_);
  SetEnabled(true);
}

bool XMAContext::WaitIdle(bool poll) {
  if (poll) {
    return std::unique_lock(lock_, std::try_to_lock).owns_lock();
  }
  std::scoped_lock lock(lock_);
  return true;
}

void XMAContext::Clear() {
  std::lock_guard<std::mutex> lock(lock_);
  REXAPU_DEV("XMAContext: reset context {}", GetID());

  auto context_ptr = GetAddressSpace()->TranslateVirtual(GetGuestPtr());
  XMA_CONTEXT_DATA data(context_ptr);
  ClearLocked(&data);
  data.Store(context_ptr);
}

void XMAContext::ClearLocked(XMA_CONTEXT_DATA* data) {
  data->input_buffer_0_valid = 0;
  data->input_buffer_1_valid = 0;
  data->output_buffer_valid = 0;

  data->input_buffer_read_offset = kBitsPerPacketHeader;
  data->output_buffer_read_offset = 0;
  data->output_buffer_write_offset = 0;

  ResetDecoderState();
}

void XMAContext::ResetDecoderState() {
  if (av_context_) {
    av_context_->sample_rate = 0;
    av_context_->channels = 0;
  }
  raw_frame_.fill(0);
  decoded_frame_.fill(0);
  carry_frame_.fill(0);
  carry_valid_ = false;
  pending_output_limit_ = 0;
  pending_start_skip_ = 0;
  current_frame_remaining_subframes_ = 0;
  loop_frame_output_limit_ = 0;
  loop_start_skip_pending_ = false;
  pcm_queue_bytes_ = 0;
  pcm_passthrough_ = false;
  mp3_buffer_bytes_ = 0;
  if (mp3_context_) {
    avcodec_flush_buffers(mp3_context_);
  }
}

void XMAContext::Disable() {
  std::lock_guard<std::mutex> lock(lock_);
  SetEnabled(false);
}

void XMAContext::Release() {
  std::lock_guard<std::mutex> lock(lock_);
  REX_ASSERT(IsAllocated());

  SetAllocated(false);
  ResetDecoderState();
  auto context_ptr = GetAddressSpace()->TranslateVirtual(GetGuestPtr());
  std::memset(context_ptr, 0, sizeof(XMA_CONTEXT_DATA));
}

void XMAContext::SwapInputBuffer(XMA_CONTEXT_DATA* data) {
  if (data->current_buffer == 0) {
    data->input_buffer_0_valid = 0;
  } else {
    data->input_buffer_1_valid = 0;
  }
  data->current_buffer ^= 1;
  data->input_buffer_read_offset = kBitsPerPacketHeader;
}

void XMAContext::UpdateLoopStatus(XMA_CONTEXT_DATA* data) {
  if (!IsAtLoopEnd(*data)) {
    return;
  }

  const u32 loop_start = std::max(kBitsPerPacketHeader, data->loop_start);

  data->input_buffer_read_offset = loop_start;
  loop_start_skip_pending_ = true;

  if (data->loop_count < 255) {
    data->loop_count--;
  }
}

int XMAContext::GetSampleRate(int id) {
  return kIdToSampleRate[std::min(id, 3)];
}

i16 XMAContext::GetPacketNumber(size_t size, size_t bit_offset) {
  if (bit_offset < kBitsPerPacketHeader) {
    REX_ASSERT_ALWAYS();
    return -1;
  }
  if (bit_offset >= (size << 3)) {
    REX_ASSERT_ALWAYS();
    return -1;
  }
  size_t byte_offset = bit_offset >> 3;
  size_t packet_number = byte_offset / kBytesPerPacket;
  return static_cast<i16>(packet_number);
}

u32 XMAContext::GetCurrentInputBufferSize(XMA_CONTEXT_DATA* data) {
  return data->GetCurrentInputBufferPacketCount() * kBytesPerPacket;
}

u8* XMAContext::GetCurrentInputBuffer(XMA_CONTEXT_DATA* data) const {
  return GetAddressSpace()->TranslatePhysical(data->GetCurrentInputBufferAddress());
}

u32 XMAContext::GetAmountOfBitsToRead(u32 remaining_stream_bits, u32 frame_size) {
  return std::min(remaining_stream_bits, frame_size);
}

const u8* XMAContext::GetNextPacket(XMA_CONTEXT_DATA* data, u32 next_packet_index,
                                    u32 current_input_packet_count) const {
  if (next_packet_index < current_input_packet_count) {
    return GetAddressSpace()->TranslatePhysical(data->GetCurrentInputBufferAddress()) +
           size_t{next_packet_index} * kBytesPerPacket;
  }

  const u8 next_buffer_index = data->current_buffer ^ 1;
  if (!data->IsInputBufferValid(next_buffer_index)) {
    return nullptr;
  }

  const u32 next_buffer_address = data->GetInputBufferAddress(next_buffer_index);
  if (!next_buffer_address) {
    REXAPU_FAIL(nullptr, "XMAContext {}: Buffer marked valid but has null pointer!", GetID());
  }

  return GetAddressSpace()->TranslatePhysical(next_buffer_address);
}

u32 XMAContext::GetNextPacketReadOffset(u8* buffer, u32 next_packet_index,
                                        u32 current_input_packet_count) {
  while (next_packet_index < current_input_packet_count) {
    u8* next_packet = buffer + size_t{next_packet_index} * kBytesPerPacket;
    const u32 packet_frame_offset = xma::GetPacketFrameOffset(next_packet);

    if (packet_frame_offset <= kMaxFrameSizeInBits) {
      return (next_packet_index * kBitsPerPacket) + packet_frame_offset;
    }

    // No frame starts in this packet: it only continues a frame split across the packet boundary.
    // Follow its own skip count to the next packet of the same stream (Xenia Canary 7015473a7,
    // Herman S.).
    const u8 next_skip = xma::GetPacketSkipCount(next_packet);
    if (next_skip == 0xFF) {
      break;
    }
    next_packet_index += next_skip + 1;
  }

  return kBitsPerPacketHeader;
}

memory::RingBuffer XMAContext::PrepareOutputRingBuffer(XMA_CONTEXT_DATA* data) {
  const u32 output_capacity = data->output_buffer_block_count * kOutputBytesPerBlock;
  const u32 output_read_offset = data->output_buffer_read_offset * kOutputBytesPerBlock;
  const u32 output_write_offset = data->output_buffer_write_offset * kOutputBytesPerBlock;

  if (output_capacity > kOutputMaxSizeBytes) {
    REXAPU_WARN(
        "XMAContext {}: Output buffer exceeds expected size! "
        "(size {}, max {})",
        GetID(), output_capacity, kOutputMaxSizeBytes);
  }

  u8* output_buffer = GetAddressSpace()->TranslatePhysical(data->output_buffer_ptr);

  memory::RingBuffer output_rb(output_buffer, output_capacity);
  output_rb.SetReadOffset(output_read_offset);
  output_rb.SetWriteOffset(output_write_offset);
  remaining_subframe_blocks_in_output_buffer_ =
      static_cast<i32>(output_rb.GetWriteCount() / kOutputBytesPerBlock);

  return output_rb;
}

PacketFrame XMAContext::GetPacketInfo(u8* packet, u32 frame_offset) {
  PacketFrame packet_info = {};
  packet_info.current_frame_offset = frame_offset;

  const u32 first_frame_offset = xma::GetPacketFrameOffset(packet);
  memory::BitStream stream(packet, kBitsPerPacket);
  stream.SetOffset(first_frame_offset);

  // Reports the first frame starting at or after frame_offset (Xenia Edge 5dd1cdbbf, Herman S.),
  // and the frame at frame_offset itself as the current one.
  bool resolved = false;
  auto consider_frame = [&](u32 offset, u32 size) {
    if (!resolved && offset >= frame_offset) {
      resolved = true;
      packet_info.current_frame_offset = offset;
    }
    if (offset != frame_offset) {
      return;
    }
    packet_info.current_frame = packet_info.frame_count;
    packet_info.current_frame_size = size;
  };

  if (frame_offset < first_frame_offset) {
    packet_info.current_frame = 0;
    packet_info.current_frame_size = first_frame_offset - frame_offset;
    resolved = true;
  }

  bool has_split_header_frame = false;
  while (true) {
    if (stream.GetBitsRemaining() < kBitsPerFrameHeader) {
      has_split_header_frame = stream.GetBitsRemaining() > 0;
      if (has_split_header_frame) {
        consider_frame(static_cast<u32>(stream.GetOffsetBits()), 0);
      }
      break;
    }

    const u64 frame_size = stream.Peek(kBitsPerFrameHeader);
    if (frame_size == 0 || frame_size == xma::kMaxFrameLength) {
      break;
    }

    consider_frame(static_cast<u32>(stream.GetOffsetBits()), static_cast<u32>(frame_size));

    packet_info.frame_count++;

    if (frame_size > stream.GetBitsRemaining()) {
      break;
    }

    stream.Advance(frame_size - 1);

    if (stream.Read(1) == 0) {
      break;
    }
  }

  if (xma::IsPacketXMA2Type(packet)) {
    const u8 xma2_frame_count = xma::GetPacketFrameCount(packet);
    if (xma2_frame_count > packet_info.frame_count) {
      if (packet_info.current_frame_size == 0) {
        packet_info.current_frame = packet_info.frame_count;
      }
      packet_info.frame_count = xma2_frame_count;
    }
  } else if (has_split_header_frame) {
    // XMA1 packet where a trailing frame's 15-bit header spans into the next packet:
    // count it so the preceding frame advances to its offset and the split-header frame
    // itself is treated as the last frame in this packet instead of wrapping back.
    if (packet_info.current_frame_size == 0 && stream.GetOffsetBits() == frame_offset) {
      packet_info.current_frame = packet_info.frame_count;
    }
    packet_info.frame_count++;
  }
  return packet_info;
}

void XMAContext::StoreContextMerged(const XMA_CONTEXT_DATA& data,
                                    const XMA_CONTEXT_DATA& initial_data, u8* context_ptr) {
  XMA_CONTEXT_DATA fresh(context_ptr);

  fresh.loop_count = data.loop_count;
  fresh.output_buffer_write_offset = data.output_buffer_write_offset;
  if (initial_data.input_buffer_0_valid && !data.input_buffer_0_valid) {
    fresh.input_buffer_0_valid = 0;
  }
  if (initial_data.input_buffer_1_valid && !data.input_buffer_1_valid) {
    fresh.input_buffer_1_valid = 0;
  }

  if (initial_data.output_buffer_valid && !data.output_buffer_valid) {
    fresh.output_buffer_valid = 0;
  }

  fresh.input_buffer_read_offset = data.input_buffer_read_offset;
  fresh.error_status = data.error_status;
  fresh.current_buffer = data.current_buffer;

  fresh.Store(context_ptr);
}

u8 XMAContext::Consume(memory::RingBuffer* output_rb, const XMA_CONTEXT_DATA* data) {
  if (!current_frame_remaining_subframes_) {
    return 0;
  }

  if (loop_frame_output_limit_ > 0) {
    const u8 total_subframes = (kBytesPerFrameChannel / kOutputBytesPerBlock) << data->is_stereo;
    const u8 consumed = total_subframes - current_frame_remaining_subframes_;
    if (consumed >= loop_frame_output_limit_) {
      remaining_subframe_blocks_in_output_buffer_ -= data->output_buffer_padding;
      current_frame_remaining_subframes_ = 0;
      loop_frame_output_limit_ = 0;
      return 0;
    }
  }

  const u8 subframe_decode_count_min = std::max(static_cast<u32>(1), data->subframe_decode_count);
  i8 subframes_to_write = std::min(static_cast<i8>(current_frame_remaining_subframes_),
                                   static_cast<i8>(subframe_decode_count_min));

  if (loop_frame_output_limit_ > 0) {
    const u8 total_subframes = (kBytesPerFrameChannel / kOutputBytesPerBlock) << data->is_stereo;
    const u8 consumed = total_subframes - current_frame_remaining_subframes_;
    const i8 remaining_until_limit = static_cast<i8>(loop_frame_output_limit_ - consumed);
    if (subframes_to_write > remaining_until_limit) {
      subframes_to_write = remaining_until_limit;
    }
  }

  const i8 raw_frame_read_offset = static_cast<i8>(
      static_cast<i32>((kBytesPerFrameChannel / kOutputBytesPerBlock) << data->is_stereo) -
      current_frame_remaining_subframes_);
  REX_ASSERT(raw_frame_read_offset >= 0);

  output_rb->Write(
      raw_frame_.data() + static_cast<i64>(kOutputBytesPerBlock) * raw_frame_read_offset,
      static_cast<size_t>(subframes_to_write) * kOutputBytesPerBlock);

  const i8 headroom = (current_frame_remaining_subframes_ - subframes_to_write == 0)
                          ? static_cast<i8>(data->output_buffer_padding)
                          : i8{0};

  remaining_subframe_blocks_in_output_buffer_ -= subframes_to_write + headroom;
  current_frame_remaining_subframes_ -= subframes_to_write;
  return static_cast<u8>(subframes_to_write);
}

int XMAContext::PrepareDecoder(int sample_rate, bool is_two_channel) {
  sample_rate = GetSampleRate(sample_rate);

  u32 channels = is_two_channel ? 2 : 1;
  if (av_context_->sample_rate != sample_rate ||
      av_context_->channels != static_cast<int>(channels)) {
    REXAPU_DEV("XMAContext {}: Codec reinit, rate {} to {}, channels {} to {}", GetID(),
               av_context_->sample_rate, sample_rate, av_context_->channels, channels);
    avcodec_free_context(&av_context_);
    av_context_ = avcodec_alloc_context3(av_codec_);

    av_context_->sample_rate = sample_rate;
    av_context_->channels = static_cast<int>(channels);
    av_context_->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;

    if (avcodec_open2(av_context_, av_codec_, nullptr) < 0) {
      REXAPU_FAIL(-1, "XMAContext: Failed to reopen FFmpeg context");
    }
    return 1;
  }
  return 0;
}

void XMAContext::PreparePacket(u32 frame_size, u32 frame_padding) {
  av_packet_->data = xma_frame_.data();
  av_packet_->size = static_cast<int>(1 + ((frame_padding + frame_size) / 8) +
                                      (((frame_padding + frame_size) % 8) ? 1 : 0));

  auto padding_end = av_packet_->size * 8 - (8 + frame_padding + frame_size);
  REX_ASSERT(padding_end < 8);
  xma_frame_[0] = ((frame_padding & 7) << 5) | ((padding_end & 7) << 2);
}

bool XMAContext::DecodePacket(AVCodecContext* av_context, const AVPacket* av_packet,
                              AVFrame* av_frame) const {
  auto ret = avcodec_send_packet(av_context, av_packet);
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, sizeof(errbuf));
    REXAPU_FAIL(false, "XMAContext {}: Error sending packet for decoding, {} ({})", GetID(), errbuf,
                ret);
  }
  ret = avcodec_receive_frame(av_context, av_frame);

  if (ret == AVERROR(EAGAIN)) {
    return false;
  }
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, sizeof(errbuf));
    REXAPU_FAIL(false, "XMAContext {}: Error during decoding, {} ({})", GetID(), errbuf, ret);
  }
  return true;
}

bool XMAContext::IsPcmPassthroughPacket(const u8* packet) {
  const u32 magic = (static_cast<u32>(packet[0]) << 24) | (static_cast<u32>(packet[1]) << 16) |
                    (static_cast<u32>(packet[2]) << 8) | packet[3];
  if (magic != kPcmPacketMagic) {
    return false;
  }
  // The magic alone is one XMA packet in 2^32; the sample count, the codec and
  // the channel byte take that down far enough to be safe on a path every sound
  // in the title travels through.
  const u32 sample_count = (static_cast<u32>(packet[4]) << 8) | packet[5];
  const u8 codec = packet[6];
  const u8 channel = packet[7];
  if (codec <= kPcmCodecMp3 && channel <= 1 && sample_count != 0 &&
      sample_count <= kPcmMaxSamplesPerPacket) {
    return true;
  }
  REXAPU_WARN("XMAContext: 'LPCM' packet rejected (samples {}, codec {}, channel {})", sample_count,
              codec, channel);
  return false;
}

void XMAContext::PushPcmBytes(const u8* be_samples, u32 bytes) {
  if (pcm_queue_bytes_ + bytes > pcm_queue_.size()) {
    REXAPU_ERROR("XMAContext {}: passthrough queue overflow ({} + {})", GetID(), pcm_queue_bytes_,
                 bytes);
    return;
  }
  std::memcpy(pcm_queue_.data() + pcm_queue_bytes_, be_samples, bytes);
  pcm_queue_bytes_ += bytes;
}

void XMAContext::PushHostSample(i32 sample) {
  if (pcm_queue_bytes_ + kBytesPerSample > pcm_queue_.size()) {
    return;
  }
  const i16 clamped = static_cast<i16>(std::clamp(sample, -32768, 32767));
  const i16 swapped = rex::byte_swap(clamped);
  std::memcpy(pcm_queue_.data() + pcm_queue_bytes_, &swapped, kBytesPerSample);
  pcm_queue_bytes_ += kBytesPerSample;
}

void XMAContext::AppendRawPcm(const u8* packet, u32 sample_count) {
  // Already big-endian int16, which is exactly what raw_frame_ holds.
  PushPcmBytes(packet + kPcmPacketHeaderBytes,
               std::min(sample_count * kBytesPerSample, kPcmBytesPerPacket));
}

namespace {

const i32 kImaStep[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,   21,    23,
    25,    28,    31,    34,    37,    41,    45,    50,    55,    60,    66,   73,    80,
    88,    97,    107,   118,   130,   143,   157,   173,   190,   209,   230,  253,   279,
    307,   337,   371,   408,   449,   494,   544,   598,   658,   724,   796,  876,   963,
    1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,  2272,  2499,  2749, 3024,  3327,
    3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,  9493, 10442, 11487,
    12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};

const i32 kImaIndex[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};

// MPEG-1 Layer III only: the bank writer never emits anything else.
u32 Mp3FrameLength(const u8* p, u32 available) {
  static const u32 kBitrate[16] = {0,   32,  40,  48,  56,  64,  80,  96,
                                   112, 128, 160, 192, 224, 256, 320, 0};
  static const u32 kSampleRate[4] = {44100, 48000, 32000, 0};
  if (available < 4 || p[0] != 0xFF || (p[1] & 0xE0) != 0xE0) {
    return 0;
  }
  const u32 version = (p[1] >> 3) & 3;
  const u32 layer = (p[1] >> 1) & 3;
  const u32 bitrate_index = p[2] >> 4;
  const u32 rate_index = (p[2] >> 2) & 3;
  const u32 padding = (p[2] >> 1) & 1;
  if (version != 3 || layer != 1 || bitrate_index == 0 || bitrate_index == 15 || rate_index == 3) {
    return 0;
  }
  return (144 * kBitrate[bitrate_index] * 1000 / kSampleRate[rate_index]) + padding;
}

}  // namespace

void XMAContext::AppendImaAdpcm(const u8* packet, u32 sample_count) {
  const u8* block = packet + kPcmPacketHeaderBytes;
  i32 predictor = static_cast<i16>((block[0] << 8) | block[1]);
  i32 index = std::clamp<i32>(block[2], 0, 88);

  PushHostSample(predictor);
  for (u32 i = 0; i + 1 < sample_count; ++i) {
    const u32 byte_index = 4 + (i >> 1);
    if (byte_index >= kPcmBytesPerPacket) {
      break;
    }
    const u8 byte = block[byte_index];
    const u8 code = (i & 1) ? (byte >> 4) : (byte & 0x0F);

    const i32 step = kImaStep[index];
    i32 delta = step >> 3;
    if (code & 4)
      delta += step;
    if (code & 2)
      delta += step >> 1;
    if (code & 1)
      delta += step >> 2;

    predictor = (code & 8) ? predictor - delta : predictor + delta;
    predictor = std::clamp(predictor, -32768, 32767);
    index = std::clamp(index + kImaIndex[code], 0, 88);
    PushHostSample(predictor);
  }
}

bool XMAContext::PrepareMp3Decoder() {
  if (mp3_context_) {
    return true;
  }
  const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_MP3);
  if (!codec) {
    REXAPU_ERROR("XMAContext {}: no MP3 decoder in this ffmpeg build", GetID());
    return false;
  }
  mp3_context_ = avcodec_alloc_context3(codec);
  if (!mp3_context_ || avcodec_open2(mp3_context_, codec, nullptr) < 0) {
    REXAPU_ERROR("XMAContext {}: failed to open the MP3 decoder", GetID());
    return false;
  }
  mp3_frame_ = av_frame_alloc();
  mp3_packet_ = av_packet_alloc();
  return mp3_frame_ && mp3_packet_;
}

void XMAContext::AppendMp3Payload(const u8* packet) {
  const u32 payload_bytes = std::min<u32>((static_cast<u32>(packet[8]) << 8) | packet[9],
                                          kBytesPerPacket - kMp3PacketHeaderBytes);
  mp3_channel_ = packet[7];

  if (mp3_buffer_bytes_ + payload_bytes > mp3_buffer_.size()) {
    // Only reachable if the queue stayed full long enough to stall the drain;
    // dropping the backlog costs a frame and keeps the stream moving.
    REXAPU_WARN("XMAContext {}: MP3 buffer overflow, dropping {} buffered bytes", GetID(),
                mp3_buffer_bytes_);
    mp3_buffer_bytes_ = 0;
  }
  std::memcpy(mp3_buffer_.data() + mp3_buffer_bytes_, packet + kMp3PacketHeaderBytes,
              payload_bytes);
  mp3_buffer_bytes_ += payload_bytes;
}

bool XMAContext::DrainMp3Frames() {
  if (!PrepareMp3Decoder()) {
    return false;
  }

  bool decoded_any = false;
  while (true) {
    // Resync: skip anything that is not a frame header.
    u32 skip = 0;
    u32 frame_length = 0;
    while (skip + 4 <= mp3_buffer_bytes_) {
      frame_length = Mp3FrameLength(mp3_buffer_.data() + skip, mp3_buffer_bytes_ - skip);
      if (frame_length) {
        break;
      }
      ++skip;
    }
    if (skip) {
      mp3_buffer_bytes_ -= skip;
      std::memmove(mp3_buffer_.data(), mp3_buffer_.data() + skip, mp3_buffer_bytes_);
    }
    if (!frame_length || frame_length > mp3_buffer_bytes_) {
      break;  // Header not seen yet, or the frame is still being streamed in.
    }
    // Leave room for the frame this decode will produce.
    if (pcm_queue_bytes_ + kMp3SamplesPerFrame * kBytesPerSample > pcm_queue_.size()) {
      break;
    }

    mp3_packet_->data = mp3_buffer_.data();
    mp3_packet_->size = static_cast<int>(frame_length);
    if (DecodePacket(mp3_context_, mp3_packet_, mp3_frame_)) {
      const u32 channels = static_cast<u32>(mp3_context_->channels);
      const u32 channel = std::min<u32>(mp3_channel_, channels ? channels - 1 : 0);
      const int samples = mp3_frame_->nb_samples;
      if (mp3_frame_->format == AV_SAMPLE_FMT_FLTP) {
        const auto* in = reinterpret_cast<const float*>(mp3_frame_->data[channel]);
        for (int i = 0; i < samples; ++i) {
          PushHostSample(static_cast<i32>(rex::clamp_float(in[i], -1.0f, 1.0f) * 32767.0f));
        }
      } else if (mp3_frame_->format == AV_SAMPLE_FMT_S16P) {
        const auto* in = reinterpret_cast<const i16*>(mp3_frame_->data[channel]);
        for (int i = 0; i < samples; ++i) {
          PushHostSample(in[i]);
        }
      } else {
        REXAPU_ERROR("XMAContext {}: unexpected MP3 sample format {}", GetID(),
                     static_cast<int>(mp3_frame_->format));
      }
      decoded_any = true;
    }

    mp3_buffer_bytes_ -= frame_length;
    std::memmove(mp3_buffer_.data(), mp3_buffer_.data() + frame_length, mp3_buffer_bytes_);
  }
  return decoded_any;
}

// Hands one passthrough packet to the queue and steps the input cursor to the
// next packet. Frames are pulled back out by EmitPcmFrame, so the subframe and
// Consume machinery downstream sees exactly what a decoded XMA frame produces.
void XMAContext::DecodePcmPassthrough(XMA_CONTEXT_DATA* data, const u8* packet, u32 packet_index,
                                      u32 current_input_packet_count) {
  const u32 sample_count = (static_cast<u32>(packet[4]) << 8) | packet[5];
  const u8 codec = packet[6];

  if (!pcm_passthrough_) {
    pcm_passthrough_ = true;
    // Any XMA tail belongs to a different stream.
    carry_valid_ = false;
    pcm_queue_bytes_ = 0;
    mp3_buffer_bytes_ = 0;
    REXAPU_INFO("XMAContext {}: passthrough engaged (codec {}, rate id {}, stereo {})", GetID(),
                codec, static_cast<u32>(data->sample_rate), static_cast<u32>(data->is_stereo));
  }

  switch (codec) {
    case kPcmCodecRaw:
      AppendRawPcm(packet, sample_count);
      break;
    case kPcmCodecIma:
      AppendImaAdpcm(packet, sample_count);
      break;
    case kPcmCodecMp3:
      AppendMp3Payload(packet);
      DrainMp3Frames();
      break;
    default:
      break;
  }

  const u32 next_packet_index = packet_index + 1;
  if (next_packet_index < current_input_packet_count) {
    data->input_buffer_read_offset = (next_packet_index * kBitsPerPacket) + kBitsPerPacketHeader;
  } else {
    SwapInputBuffer(data);
  }

  ++pcm_progress_;
  EmitPcmFrame(data);
}

bool XMAContext::EmitPcmFrame(const XMA_CONTEXT_DATA* data) {
  const u32 frame_bytes = kBytesPerFrameChannel << data->is_stereo;
  if (pcm_queue_bytes_ < frame_bytes) {
    return false;
  }

  std::memcpy(raw_frame_.data(), pcm_queue_.data(), frame_bytes);
  pcm_queue_bytes_ -= frame_bytes;
  std::memmove(pcm_queue_.data(), pcm_queue_.data() + frame_bytes, pcm_queue_bytes_);

  current_frame_remaining_subframes_ = static_cast<u8>(4 << data->is_stereo);
  loop_frame_output_limit_ = 0;
  ++pcm_progress_;
  return true;
}

void XMAContext::Decode(XMA_CONTEXT_DATA* data) {
  REX_PROFILE_SCOPE("apu");

  if (!data->IsAnyInputBufferValid()) {
    // The passthrough queue outlives the input buffers: a full frame may still
    // be assembled from packets already consumed.
    if (pcm_passthrough_ && current_frame_remaining_subframes_ == 0) {
      if (!EmitPcmFrame(data) && mp3_buffer_bytes_ && DrainMp3Frames()) {
        EmitPcmFrame(data);
      }
    }
    return;
  }

  if (current_frame_remaining_subframes_ > 0) {
    return;
  }

  // A passthrough packet carries more than one frame's worth of samples, so the
  // queue usually already holds the next frame without touching a new packet.
  if (pcm_passthrough_) {
    if (EmitPcmFrame(data)) {
      return;
    }
    if (mp3_buffer_bytes_ && DrainMp3Frames() && EmitPcmFrame(data)) {
      return;
    }
  }

  if (!data->IsCurrentInputBufferValid()) {
    SwapInputBuffer(data);
    if (!data->IsCurrentInputBufferValid()) {
      return;
    }
  }

  u8* current_input_buffer = GetCurrentInputBuffer(data);

  input_buffer_.fill(0);

  const bool is_loop_end_frame = IsAtLoopEnd(*data);

  if (!data->output_buffer_block_count) {
    REXAPU_ERROR("XMAContext {}: Received 0 for output_buffer_block_count!", GetID());
    return;
  }

  if (data->input_buffer_read_offset < kBitsPerPacketHeader) {
    data->input_buffer_read_offset = kBitsPerPacketHeader;
  }

  const u32 current_input_size = GetCurrentInputBufferSize(data);
  const u32 current_input_packet_count = current_input_size / kBytesPerPacket;

  if (data->input_buffer_read_offset >= size_t{current_input_size} * 8) {
    REXAPU_ERROR("XMAContext {}: Input read offset {} is at or past the end of the input buffer",
                 GetID(), static_cast<u32>(data->input_buffer_read_offset));
    SwapInputBuffer(data);
    return;
  }

  const i16 packet_index = GetPacketNumber(current_input_size, data->input_buffer_read_offset);

  if (packet_index == -1) {
    REXAPU_ERROR("XMAContext {}: Invalid packet index, input read offset {}", GetID(),
                 static_cast<u32>(data->input_buffer_read_offset));
    return;
  }

  u8* packet = current_input_buffer + static_cast<size_t>(packet_index) * kBytesPerPacket;
  if (IsPcmPassthroughPacket(packet)) {
    DecodePcmPassthrough(data, packet, packet_index, current_input_packet_count);
    return;
  }

  // A context is reused across streams without always being cleared, so the
  // first real XMA packet has to end passthrough mode. Left standing, the
  // leftover MP3 bytes keep decoding into the queue, the queue keeps satisfying
  // the frame request, and this XMA input is never consumed at all.
  if (pcm_passthrough_) {
    REXAPU_DEV("XMAContext {}: passthrough disengaged, back to XMA", GetID());
    pcm_passthrough_ = false;
    pcm_queue_bytes_ = 0;
    mp3_buffer_bytes_ = 0;
    if (mp3_context_) {
      avcodec_flush_buffers(mp3_context_);
    }
  }

  const u32 packet_first_frame_offset = xma::GetPacketFrameOffset(packet);
  u32 relative_offset = data->input_buffer_read_offset % kBitsPerPacket;

  if (relative_offset < packet_first_frame_offset) {
    data->input_buffer_read_offset = (packet_index * kBitsPerPacket) + packet_first_frame_offset;
    relative_offset = packet_first_frame_offset;
  }

  const u8 skip_count = xma::GetPacketSkipCount(packet);

  if (skip_count == 0xFF) {
    u32 next_input_offset =
        GetNextPacketReadOffset(current_input_buffer, packet_index + 1, current_input_packet_count);
    if (next_input_offset == kBitsPerPacketHeader) {
      SwapInputBuffer(data);
    }
    data->input_buffer_read_offset = next_input_offset;
    return;
  }

  PacketFrame packet_info = GetPacketInfo(packet, relative_offset);

  // Games can write loop_start one bit short of the frame boundary (Xenia Edge 5dd1cdbbf, Herman
  // S.).
  if (loop_start_skip_pending_ && packet_info.current_frame_offset != relative_offset) {
    relative_offset = packet_info.current_frame_offset;
    data->input_buffer_read_offset = (packet_index * kBitsPerPacket) + relative_offset;
    packet_info = GetPacketInfo(packet, relative_offset);
  }

  const u32 packet_to_skip = skip_count + 1;
  const u32 next_packet_index = packet_index + packet_to_skip;

  if (packet_info.current_frame_size == 0) {
    const u8* next_packet = GetNextPacket(data, next_packet_index, current_input_packet_count);
    if (!next_packet) {
      SwapInputBuffer(data);
      return;
    }
    std::memcpy(input_buffer_.data(), packet + kBytesPerPacketHeader, kBytesPerPacketData);
    std::memcpy(input_buffer_.data() + kBytesPerPacketData, next_packet + kBytesPerPacketHeader,
                kBytesPerPacketData);

    memory::BitStream combined(input_buffer_.data(),
                               size_t{kBitsPerPacket - kBitsPerPacketHeader} * 2);
    combined.SetOffset(relative_offset - kBitsPerPacketHeader);

    u64 frame_size = combined.Peek(kBitsPerFrameHeader);
    if (frame_size == xma::kMaxFrameLength) {
      data->error_status = 4;
      return;
    }
    packet_info.current_frame_size = static_cast<u32>(frame_size);
  }

  memory::BitStream stream(current_input_buffer,
                           (static_cast<size_t>(packet_index) + 1) * kBitsPerPacket);
  stream.SetOffset(data->input_buffer_read_offset);

  const u64 bits_to_copy = GetAmountOfBitsToRead(static_cast<u32>(stream.GetBitsRemaining()),
                                                 packet_info.current_frame_size);

  if (bits_to_copy == 0) {
    REXAPU_ERROR("XMAContext {}: There are no bits to copy!", GetID());
    SwapInputBuffer(data);
    return;
  }

  if (packet_info.IsLastFrameInPacket()) {
    if (stream.GetBitsRemaining() < packet_info.current_frame_size) {
      const u8* next_packet = GetNextPacket(data, next_packet_index, current_input_packet_count);
      if (!next_packet) {
        data->error_status = 4;
        return;
      }
      std::memcpy(input_buffer_.data() + kBytesPerPacketData, next_packet + kBytesPerPacketHeader,
                  kBytesPerPacketData);
    }
  }

  std::memcpy(input_buffer_.data(), packet + kBytesPerPacketHeader, kBytesPerPacketData);

  stream =
      memory::BitStream(input_buffer_.data(), size_t{kBitsPerPacket - kBitsPerPacketHeader} * 2);
  stream.SetOffset(relative_offset - kBitsPerPacketHeader);

  xma_frame_.fill(0);

  const u32 padding_start =
      static_cast<u8>(stream.Copy(xma_frame_.data() + 1, packet_info.current_frame_size));

  decoded_frame_.fill(0);

  if (PrepareDecoder(data->sample_rate, static_cast<bool>(data->is_stereo)) == 1) {
    // A reopened codec restarts its output, so the carried tail is stale.
    carry_valid_ = false;
  }
  PreparePacket(packet_info.current_frame_size, padding_start);
  const bool decoded = DecodePacket(av_context_, av_packet_, av_frame_);
  if (decoded) {
    ConvertFrame(reinterpret_cast<const u8**>(&av_frame_->data), static_cast<bool>(data->is_stereo),
                 decoded_frame_.data());

    const size_t pad_bytes = kDecoderStartPadding * kBytesPerSample << data->is_stereo;
    const size_t carry_bytes = (kBytesPerFrameChannel << data->is_stereo) - pad_bytes;

    const u8 decoded_output_limit =
        is_loop_end_frame ? static_cast<u8>((data->loop_subframe_end + 1) << data->is_stereo) : 0;
    const u8 decoded_start_skip =
        loop_start_skip_pending_ ? static_cast<u8>(data->loop_subframe_skip << data->is_stereo) : 0;
    loop_start_skip_pending_ = false;

    if (carry_valid_) {
      std::memcpy(raw_frame_.data(), carry_frame_.data(), carry_bytes);
      std::memcpy(raw_frame_.data() + carry_bytes, decoded_frame_.data(), pad_bytes);

      current_frame_remaining_subframes_ = 4 << data->is_stereo;
      loop_frame_output_limit_ = pending_output_limit_;
      current_frame_remaining_subframes_ -=
          std::min(pending_start_skip_, current_frame_remaining_subframes_);
    }

    std::memcpy(carry_frame_.data(), decoded_frame_.data() + pad_bytes, carry_bytes);
    carry_valid_ = true;
    pending_output_limit_ = decoded_output_limit;
    pending_start_skip_ = decoded_start_skip;
  } else {
    // A skipped frame breaks adjacency, so the carry is discarded.
    carry_valid_ = false;
  }

  if (is_loop_end_frame) {
    UpdateLoopStatus(data);
    return;
  }

  if (!packet_info.IsLastFrameInPacket()) {
    const u32 next_frame_offset = (data->input_buffer_read_offset + bits_to_copy) % kBitsPerPacket;
    data->input_buffer_read_offset = (packet_index * kBitsPerPacket) + next_frame_offset;
    return;
  }

  u32 next_input_offset =
      GetNextPacketReadOffset(current_input_buffer, next_packet_index, current_input_packet_count);

  if (next_input_offset == kBitsPerPacketHeader) {
    SwapInputBuffer(data);
    if (data->IsAnyInputBufferValid()) {
      next_input_offset = xma::GetPacketFrameOffset(
          GetAddressSpace()->TranslatePhysical(data->GetCurrentInputBufferAddress()));

      if (next_input_offset > kMaxFrameSizeInBits) {
        SwapInputBuffer(data);
        return;
      }
    }
  }
  data->input_buffer_read_offset = next_input_offset;
}

void XMAContext::ConvertFrame(const u8** samples, bool is_two_channel, u8* output_buffer) {
  constexpr f32 kScale = (1 << 15) - 1;
  auto out = reinterpret_cast<i16*>(output_buffer);

  static_assert(kSamplesPerFrame % 8 == 0);
  const auto in_channel_0 = reinterpret_cast<const f32*>(samples[0]);
  const simde__m128 scale_mm = simde_mm_set1_ps(kScale);
  if (is_two_channel) {
    const auto in_channel_1 = reinterpret_cast<const f32*>(samples[1]);
    const simde__m128i shufmask =
        simde_mm_set_epi8(14, 15, 6, 7, 12, 13, 4, 5, 10, 11, 2, 3, 8, 9, 0, 1);
    for (u32 i = 0; i < kSamplesPerFrame; i += 4) {
      simde__m128 in_mm0 = simde_mm_loadu_ps(&in_channel_0[i]);
      simde__m128 in_mm1 = simde_mm_loadu_ps(&in_channel_1[i]);
      in_mm0 = simde_mm_mul_ps(in_mm0, scale_mm);
      in_mm1 = simde_mm_mul_ps(in_mm1, scale_mm);
      simde__m128i out_mm0 = simde_mm_cvtps_epi32(in_mm0);
      simde__m128i out_mm1 = simde_mm_cvtps_epi32(in_mm1);
      simde__m128i out_mm = simde_mm_packs_epi32(out_mm0, out_mm1);
      out_mm = simde_mm_shuffle_epi8(out_mm, shufmask);
      simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(&out[size_t{i} * 2]), out_mm);
    }
  } else {
    const simde__m128i shufmask =
        simde_mm_set_epi8(14, 15, 12, 13, 10, 11, 8, 9, 6, 7, 4, 5, 2, 3, 0, 1);
    for (u32 i = 0; i < kSamplesPerFrame; i += 8) {
      simde__m128 in_mm0 = simde_mm_loadu_ps(&in_channel_0[i]);
      simde__m128 in_mm1 = simde_mm_loadu_ps(&in_channel_0[i + 4]);
      in_mm0 = simde_mm_mul_ps(in_mm0, scale_mm);
      in_mm1 = simde_mm_mul_ps(in_mm1, scale_mm);
      simde__m128i out_mm0 = simde_mm_cvtps_epi32(in_mm0);
      simde__m128i out_mm1 = simde_mm_cvtps_epi32(in_mm1);
      simde__m128i out_mm = simde_mm_packs_epi32(out_mm0, out_mm1);
      out_mm = simde_mm_shuffle_epi8(out_mm, shufmask);
      simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(&out[i]), out_mm);
    }
  }
}

}  // namespace rex::kernel
