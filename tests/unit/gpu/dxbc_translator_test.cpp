/**
 * @file        tests/unit/gpu/dxbc_translator_test.cpp
 * @brief       The DXBC translator builds in unit_tests and its shader code walks whole.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/state.h>

#include "dxbc_translate_fixture.h"
#include "gpu/xenos/format/dxbc.h"
#include "gpu/xenos/xenos_settings.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
using rex::u8;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

bool StartsWithDXBC(const std::vector<u8>& bytes) {
  return bytes.size() >= 4 && std::memcmp(bytes.data(), "DXBC", 4) == 0;
}

/** A container of one SHEX chunk that holds custom data of one dword, then ret. */
std::vector<u8> HandBuiltContainer() {
  namespace dxbc = rex::gpu::dxbc;
  const u32 code[] = {
      dxbc::VersionToken(dxbc::ProgramType::kPixelShader, 5, 1),
      6,
      u32{std::to_underlying(dxbc::Opcode::kCustomData)} |
          (u32{std::to_underlying(dxbc::CustomDataClass::kComment)} << 11),
      3,
      0x12345678,
      dxbc::OpcodeToken(dxbc::Opcode::kRet, 0),
  };
  std::vector<u32> words(sizeof(dxbc::ContainerHeader) / sizeof(u32) + 1);
  auto& header = *reinterpret_cast<dxbc::ContainerHeader*>(words.data());
  header.InitializeIdentification();
  header.blob_count = 1;
  words.back() = static_cast<u32>(words.size() * sizeof(u32));
  words.push_back(std::to_underlying(dxbc::BlobHeader::FourCC::kShaderEx));
  words.push_back(sizeof(code));
  words.insert(words.end(), std::begin(code), std::end(code));
  reinterpret_cast<dxbc::ContainerHeader*>(words.data())->size_bytes =
      static_cast<u32>(words.size() * sizeof(u32));
  std::vector<u8> bytes(words.size() * sizeof(u32));
  std::memcpy(bytes.data(), words.data(), bytes.size());
  return bytes;
}

}  // namespace

REX_TEST_CASE("A trivial pixel shader translates to DXBC in RTV and ROV modes", "[gpu]") {
  XenosOwner settings;
  const std::vector<u32> ucode = rex::test::BuildTrivialPixelUcode();
  const std::vector<u8> rtv =
      rex::test::TranslateDXBC(ucode, rex::xenos::ShaderType::kPixel, false, settings);
  const std::vector<u8> rov =
      rex::test::TranslateDXBC(ucode, rex::xenos::ShaderType::kPixel, true, settings);
  CHECK(StartsWithDXBC(rtv));
  CHECK(StartsWithDXBC(rov));

  const rex::test::DXBCShaderStats rtv_stats = rex::test::WalkDXBCShader(rtv);
  const rex::test::DXBCShaderStats rov_stats = rex::test::WalkDXBCShader(rov);
  REQUIRE(rtv_stats.found);
  REQUIRE(rov_stats.found);
  CHECK(rtv_stats.instruction_count >= 1);
  CHECK(rov_stats.instruction_count > rtv_stats.instruction_count);
}

REX_TEST_CASE("The DXBC walker counts every instruction of the chunk", "[gpu]") {
  SECTION("a hand-built chunk with custom data") {
    const rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(HandBuiltContainer());
    REQUIRE(stats.found);
    CHECK(stats.instruction_count == 2);
    CHECK(stats.length_dwords == 6);
    CHECK(stats.walked_dwords == 6);
    CHECK(stats.opcodes.at(u32{std::to_underlying(rex::gpu::dxbc::Opcode::kCustomData)}) == 1);
    CHECK(stats.opcodes.at(u32{std::to_underlying(rex::gpu::dxbc::Opcode::kRet)}) == 1);
    CHECK(stats.sequence ==
          std::vector<u32>{u32{std::to_underlying(rex::gpu::dxbc::Opcode::kCustomData)},
                           u32{std::to_underlying(rex::gpu::dxbc::Opcode::kRet)}});
    CHECK(rex::test::CountOpcode(stats, rex::gpu::dxbc::Opcode::kRet) == 1);
    CHECK(rex::test::CountOpcode(stats, rex::gpu::dxbc::Opcode::kMul) == 0);
    CHECK(rex::test::FirstIndexOf(
              stats, {rex::gpu::dxbc::Opcode::kRet, rex::gpu::dxbc::Opcode::kCustomData}) == 0);
    CHECK(rex::test::LastIndexOf(
              stats, {rex::gpu::dxbc::Opcode::kRet, rex::gpu::dxbc::Opcode::kCustomData}) == 1);
    CHECK(rex::test::FirstIndexOf(stats, {rex::gpu::dxbc::Opcode::kMul}) == SIZE_MAX);
    CHECK(rex::test::LastIndexOf(stats, {rex::gpu::dxbc::Opcode::kMul}) == SIZE_MAX);
  }

  SECTION("translated shaders") {
    XenosOwner settings;
    const std::vector<u32> vertex = rex::test::BuildVertexUcode(16, 4);
    const std::vector<u32> pixel = rex::test::BuildPixelUcode(4, 32);
    const std::vector<u32> loop = rex::test::BuildLoopPixelUcode();
    const struct {
      const std::vector<u32>& ucode;
      rex::xenos::ShaderType type;
      bool rov;
    } shaders[] = {
        {vertex, rex::xenos::ShaderType::kVertex, false},
        {pixel, rex::xenos::ShaderType::kPixel, false},
        {pixel, rex::xenos::ShaderType::kPixel, true},
        {loop, rex::xenos::ShaderType::kPixel, true},
    };
    for (const auto& shader : shaders) {
      const rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(
          rex::test::TranslateDXBC(shader.ucode, shader.type, shader.rov, settings));
      REQUIRE(stats.found);
      CHECK(stats.length_dwords > 2);
      CHECK(stats.walked_dwords == stats.length_dwords);
      u32 counted = 0;
      for (const auto& [opcode, count] : stats.opcodes) {
        counted += count;
      }
      CHECK(counted == stats.instruction_count);
    }
  }

  SECTION("a cut chunk stops short") {
    std::vector<u8> bytes = HandBuiltContainer();
    // The custom data claims 9 dwords, past the end of the chunk.
    const size_t custom_length = bytes.size() - 3 * sizeof(u32);
    const u32 length = 9;
    std::memcpy(bytes.data() + custom_length, &length, sizeof(length));
    const rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(bytes);
    REQUIRE(stats.found);
    CHECK(stats.instruction_count == 0);
    CHECK(stats.walked_dwords < stats.length_dwords);
  }
}

REX_TEST_CASE("A pixel shader modification edit reaches the DXBC translation", "[gpu]") {
  XenosOwner settings;
  const std::vector<u32> ucode = rex::test::BuildTrivialPixelUcode();
  const rex::test::DXBCShaderStats generic = rex::test::WalkDXBCShader(
      rex::test::TranslateDXBC(ucode, rex::xenos::ShaderType::kPixel, false, settings));
  const rex::test::DXBCShaderStats premultiplied = rex::test::WalkDXBCShader(
      rex::test::TranslateDXBC(ucode, rex::xenos::ShaderType::kPixel, false, settings,
                               rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
                               [](rex::gpu::DXBCShaderTranslator::Modification& modification) {
                                 modification.pixel.rt0_premultiply_color_by_source_alpha = 1;
                               }));
  REQUIRE(generic.found);
  REQUIRE(premultiplied.found);
  CHECK(rex::test::CountOpcode(premultiplied, rex::gpu::dxbc::Opcode::kMul) ==
        rex::test::CountOpcode(generic, rex::gpu::dxbc::Opcode::kMul) + 1);
}

/** Tests of DXBC output for source-alpha MIN/MAX blending. */
#include "rex_test.h"

#include <array>
#include <bit>
#include <cstring>
#include <vector>

#include "gpu/xenos/format/dxbc.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"
#include "gpu/xenos/xenos_settings.h"
#include <rex/string/text.h>
#include <rex/xenos/ucode.h>

namespace {
using rex::u32;
struct TestXenosSettings : rex::gpu::XenosSettings {};

std::vector<u32> TranslateColor0(bool color, bool alpha, bool rov = false) {
  using namespace rex::gpu;
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12);
  ucode[1] = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kExecEnd) << 12;
  ucode[3] = (1 << 15) | (0b1111 << 16);
  ucode[5] = (std::to_underlying(rex::xenos::ucode::AluVectorOpcode::kMax) << 24) |
             (u32{0b111} << 29);
  TestXenosSettings settings;
  DXBCOptions options;
  DXBCShaderTranslator translator(settings, options, GraphicsProvider::GPUVendorID::kNvidia,
                                  false, rov);
  DXBCShader shader(rex::xenos::ShaderType::kPixel, 1, ucode.data(), ucode.size(),
                    std::endian::native);
  rex::string::StringBuffer disassembly;
  shader.AnalyzeUcode(disassembly, "");
  DXBCShaderTranslator::Modification modification(
      translator.GetDefaultPixelShaderModification(shader.GetDynamicAddressableRegisterCount(2)));
  modification.pixel.rt0_premultiply_color_by_source_alpha = color;
  modification.pixel.rt0_premultiply_alpha_by_source_alpha = alpha;
  auto* translation = shader.GetOrCreateTranslation(modification.value);
  REQUIRE(translator.TranslateAnalyzedShader(*translation));
  const auto& binary = translation->GetTranslatedBinary();
  std::vector<u32> words(binary.size() / sizeof(u32));
  std::memcpy(words.data(), binary.data(), binary.size());
  return words;
}

struct Instructions {
  u32 mul = 0;
  u32 flag_tests = 0;
};

Instructions CountInstructions(const std::vector<u32>& words) {
  using namespace rex::gpu::dxbc;
  REQUIRE(words.size() >= 8);
  REQUIRE(words[0] == ContainerHeader::kFourCC);
  const u32 blobs = words[7];
  REQUIRE(words.size() >= 8 + blobs);
  for (u32 b = 0; b < blobs; ++b) {
    const size_t offset = words[8 + b] / sizeof(u32);
    REQUIRE(offset + 4 <= words.size());
    if (words[offset] != std::to_underlying(BlobHeader::FourCC::kShaderEx)) continue;
    const size_t end = offset + 2 + words[offset + 1] / sizeof(u32);
    REQUIRE(end <= words.size());
    Instructions result;
    for (size_t i = offset + 4; i < end;) {
      const u32 token = words[i];
      const auto opcode = static_cast<Opcode>(token & 0x7FF);
      const u32 length = (token >> 24) & 0x7F;
      REQUIRE(length != 0);
      REQUIRE(i + length <= end);
      if (opcode == Opcode::kMul) ++result.mul;
      if (opcode == Opcode::kAnd) {
        for (size_t j = i + 1; j < i + length; ++j) {
          if (words[j] == (u32{1} << 21) || words[j] == (u32{1} << 25) ||
              words[j] == ((u32{1} << 21) | (u32{1} << 25))) ++result.flag_tests;
        }
      }
      i += length;
    }
    return result;
  }
  FAIL("DXBC has no shader code");
  return {};
}
}  // namespace

REX_TEST_CASE("DXBC RT0 MIN MAX uses only the selected premultiplication", "[gpu][dxbc]") {
  const Instructions plain = CountInstructions(TranslateColor0(false, false));
  CHECK(plain.flag_tests == 0);
  const Instructions color = CountInstructions(TranslateColor0(true, false));
  const Instructions alpha = CountInstructions(TranslateColor0(false, true));
  const Instructions both = CountInstructions(TranslateColor0(true, true));
  CHECK(color.flag_tests == 0);
  CHECK(alpha.flag_tests == 0);
  CHECK(both.flag_tests == 0);
  CHECK(color.mul == plain.mul + 1);
  CHECK(alpha.mul == plain.mul + 1);
  CHECK(both.mul == plain.mul + 2);
  const Instructions rov = CountInstructions(TranslateColor0(false, false, true));
  CHECK(CountInstructions(TranslateColor0(true, false, true)).mul == rov.mul);
  CHECK(CountInstructions(TranslateColor0(false, true, true)).mul == rov.mul);
  CHECK(CountInstructions(TranslateColor0(true, true, true)).mul == rov.mul);
}
