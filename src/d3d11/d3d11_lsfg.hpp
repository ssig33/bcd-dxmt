// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 The Porthole authors. This file was taken from https://github.com/tylerkaska112/Porthole (commit 99ec315:
// patches/0189-lossless-scaling-frame-generation.patch with the changes of 0191-lossless-scaling-d3d12-bridge-dxmt.patch) under
// GPL-3.0-or-later with the Madeira Converter Exception. Modified by BCD (thebcd69), November 2026: the place of the files in the
// prefix, the log marker, and only the frame generation shaders are expected in the shader file. See THIRD-PARTY-NOTICES.md.
// Written into dxmt/src/d3d11/ by tools/patch-dxmt-lsfg.py at build time.
//
// Lossless Scaling frame generation, run through the ordinary D3D11 interface.
//
// The shaders are NOT part of this repository or of the app: the owner's own copy of Lossless Scaling's Lossless.dll is read on the device
// by the app (only when Steam says the account owns the program), the compiled compute shaders of its frame generation are written to a
// file in the game's prefix for the length of the session, and this code reads that file. Nothing is generated without it.
//
// How the passes are chained (which shader, what it reads and writes, how many thread groups, the constant buffer) follows lsfg-vk 1.0.0
// (https://github.com/PancakeTAS/lsfg-vk, tag v1.0.0, framegen/v3.1_src and v3.1p_src), which is under the MIT licence:
//
//   Copyright (c) 2025 lsfg-vk
//
//   Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files
//   (the "Software"), to deal in the Software without restriction, including without limitation the rights to use, copy, modify, merge,
//   publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is furnished to do
//   so, subject to the following conditions:
//
//   The above copyright notice and this permission notice shall be included in all copies or substantial portions of the Software.
//
//   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
//   MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE
//   FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
//   CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
//
// (LICENSES/MIT-lsfg-vk.txt in BCD's repository.) Nothing of lsfg-vk later than 1.0.0 is used. That layout was checked by Porthole against
// the shaders in Lossless.dll 3.2.1 themselves (resource counts, thread-group sizes and the constant buffer's fields are all read out of
// each shader's own reflection data).
#pragma once

#include "d3d11_device.hpp"
#include "log/log.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

namespace dxmt::lsfg {

/// A COM pointer that does only what is needed here.
template <class T> class Ptr {
public:
  Ptr() = default;
  Ptr(const Ptr &o) : p_(o.p_) { if (p_) p_->AddRef(); }
  Ptr(Ptr &&o) noexcept : p_(o.p_) { o.p_ = nullptr; }
  Ptr &operator=(Ptr o) noexcept { std::swap(p_, o.p_); return *this; }
  ~Ptr() { if (p_) p_->Release(); }
  T **put() { reset(); return &p_; }
  void reset() { if (p_) { p_->Release(); p_ = nullptr; } }
  T *get() const { return p_; }
  T *operator->() const { return p_; }
  explicit operator bool() const { return p_ != nullptr; }
private:
  T *p_ = nullptr;
};

/// What the app asks for, now. At start from the environment (MADEIRA_LSFG_CTL = a control file, MADEIRA_LSFG_SHADERS, and the older MADEIRA_LSFG=1 switch), afterwards from the
/// control file, which the app rewrites whenever the person changes something in the game's menu: lines "enabled=1", "generated=2", "flow=1.5", "force=1", "hz=120".
/// It is looked at twice a second at most. A status file next to it ("<control file>.status") says what the passes are doing, for the menu.
struct Control {
  std::string shaderFile, ctlPath, statusPath;
  bool available = false;       // the app set something up at all
  bool enabled = false;
  bool measure = false;         // run the passes but do not show what they make (tells the cost of the passes from the cost of showing more frames)
  bool performance = false;     // the lighter pass layout (fewer, smaller intermediate pictures)
  bool force = false;           // generate even when the game is fast enough to need no help (for testing)
  uint32_t generated = 1;       // frames made between two real ones (1 = double the frame rate)
  float flowDivisor = 1.0f;     // the motion search runs at the picture's size divided by this
  double screenHz = 0;          // 0 = ask the display
  uint32_t version = 0;         // raised when the passes have to be rebuilt or started again
  uint64_t lastWrite_ = 0;
  std::chrono::steady_clock::time_point lastPoll_{};
  bool seenFile_ = false, envOn_ = false;

  Control() {
    auto env = getenvStr("MADEIRA_LSFG");
    envOn_ = env == "1";
    ctlPath = getenvStr("MADEIRA_LSFG_CTL");
    shaderFile = getenvStr("MADEIRA_LSFG_SHADERS");
    if (shaderFile.empty()) shaderFile = "C:\\ProgramData\\BCD\\lsfg.bin";   /* madeira-bcd: BCD's folder in the prefix */
    if (!ctlPath.empty()) statusPath = ctlPath + ".status";
    available = envOn_ || !ctlPath.empty();
    enabled = envOn_;
    auto g = getenvStr("MADEIRA_LSFG_GENERATED");
    if (!g.empty()) generated = (uint32_t)std::clamp(atoi(g.c_str()), 1, 3);
    auto f = getenvStr("MADEIRA_LSFG_FLOW");
    if (!f.empty()) flowDivisor = std::clamp((float)atof(f.c_str()), 1.0f, 4.0f);
    auto h = getenvStr("MADEIRA_FRAMEGEN_HZ");
    if (!h.empty()) screenHz = atof(h.c_str());
  }

  static std::string getenvStr(const char *name) {
    char buf[1024];
    DWORD n = GetEnvironmentVariableA(name, buf, sizeof buf);
    return (n > 0 && n < sizeof buf) ? std::string(buf, n) : std::string();
  }

  void poll(std::chrono::steady_clock::time_point now) {
    if (ctlPath.empty() || now - lastPoll_ < std::chrono::milliseconds(500)) return;
    lastPoll_ = now;
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (!GetFileAttributesExA(ctlPath.c_str(), GetFileExInfoStandard, &info)) {
      if (seenFile_) { seenFile_ = false; lastWrite_ = 0; apply(envOn_, generated, flowDivisor, force, screenHz, performance); }
      return;
    }
    uint64_t w = ((uint64_t)info.ftLastWriteTime.dwHighDateTime << 32) | info.ftLastWriteTime.dwLowDateTime;
    if (w == lastWrite_ && seenFile_) return;
    HANDLE f = CreateFileA(ctlPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    char buf[2048];
    DWORD got = 0;
    BOOL ok = ReadFile(f, buf, sizeof buf - 1, &got, nullptr);
    CloseHandle(f);
    if (!ok) return;
    buf[got] = 0;
    seenFile_ = true;
    lastWrite_ = w;
    bool en = enabled, fc = force;
    uint32_t gen = generated;
    float fl = flowDivisor;
    double hz = screenHz;
    bool pf = performance;
    bool ms = measure;
    for (char *line = strtok(buf, "\r\n"); line; line = strtok(nullptr, "\r\n")) {
      char *eq = strchr(line, '=');
      if (!eq) continue;
      *eq = 0;
      const char *k = line, *v = eq + 1;
      if (!strcmp(k, "enabled")) en = atoi(v) != 0;
      else if (!strcmp(k, "force")) fc = atoi(v) != 0;
      else if (!strcmp(k, "generated")) gen = (uint32_t)std::clamp(atoi(v), 1, 3);
      else if (!strcmp(k, "flow")) fl = std::clamp((float)atof(v), 1.0f, 4.0f);
      else if (!strcmp(k, "hz")) hz = atof(v);
      else if (!strcmp(k, "performance")) pf = atoi(v) != 0;
      else if (!strcmp(k, "measure")) ms = atoi(v) != 0;
    }
    measure = ms;
    apply(en, gen, fl, fc, hz, pf);
  }

  void apply(bool en, uint32_t gen, float fl, bool fc, double hz, bool pf) {
    bool rebuild = en != enabled || gen != generated || fl != flowDivisor || pf != performance;
    enabled = en; generated = gen; flowDivisor = fl; force = fc; screenHz = hz; performance = pf;
    if (rebuild) version++;
  }

  /// For the menu: "state=...", then free text lines. Written at most every couple of seconds.
  void writeStatus(const std::string &text) {
    if (statusPath.empty()) return;
    HANDLE f = CreateFileA(statusPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD put = 0;
    WriteFile(f, text.data(), (DWORD)text.size(), &put, nullptr);
    CloseHandle(f);
  }
};

inline Control &control() {
  static Control c;
  return c;
}

/// Frame generation is for the game, not for the programs that start it: Rockstar's Launcher and Social Club helper, Steam, the Epic and EA clients and every browser helper also present
/// through Direct3D, and the control file is the same for all of them (they share the prefix), so each ran the passes on its own window (a 1280x600 and a 700x800 window at 2-8 FPS)
/// and the game's own start-up suffered. Decided once per process from its program name; MADEIRA_LSFG_ANY_PROCESS=1 lifts it.
inline bool processAllowed() {
  static int allowed = -1;
  if (allowed >= 0) return allowed == 1;
  char path[MAX_PATH] = {};
  DWORD n = GetModuleFileNameA(nullptr, path, sizeof path);
  std::string name(path, n < sizeof path ? n : 0);
  size_t slash = name.find_last_of("\\/");
  if (slash != std::string::npos) name = name.substr(slash + 1);
  for (auto &c : name) c = (char)tolower((unsigned char)c);
  static const char *deny[] = {"helper", "launcher", "service", "webview", "crashhandler", "crashreport", "reporter", "setup", "install", "unins", "steam.exe", "upc.exe", "uplay",
                               "eadesktop", "eabackground", "ealink", "origin.exe", "galaxyclient", "cefsubprocess", "dockhost", "wineboot", "explorer.exe", "playgtav.exe"};
  bool ok = true;
  for (auto *d : deny) if (name.find(d) != std::string::npos) ok = false;
  if (Control::getenvStr("MADEIRA_LSFG_ANY_PROCESS") == "1") ok = true;
  allowed = ok ? 1 : 0;
  if (control().available) Logger::info(std::format("[lsfg] madeira-bcd {} {} get frame generation", name, ok ? "may" : "may not (a launcher or helper program)"));
  return ok;
}

/// The compiled shaders, by the resource id they have in Lossless.dll. File: "LSFG", u32 version 1, u32 count, then (u32 id, u32 size, bytes) each.
class ShaderStore {
public:
  static ShaderStore &get() { static ShaderStore s; return s; }
  /// Reads the file once it exists; asked again later (the app writes it when the person switches the feature on), it tries again while nothing has been loaded.
  bool load() {
    if (!blobs_.empty()) return true;
    HANDLE f = CreateFileA(control().shaderFile.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
      error_ = "the shader file is not there (" + control().shaderFile + ")";
      WARN("[lsfg] ", error_);
      return false;
    }
    LARGE_INTEGER sz{};
    GetFileSizeEx(f, &sz);
    std::vector<uint8_t> data((size_t)sz.QuadPart);
    DWORD got = 0;
    bool ok = sz.QuadPart > 12 && sz.QuadPart < (256ll << 20) && ReadFile(f, data.data(), (DWORD)data.size(), &got, nullptr) && got == data.size();
    CloseHandle(f);
    if (!ok || std::memcmp(data.data(), "LSFG", 4) != 0) {
      error_ = "the shader file cannot be read";
      WARN("[lsfg] ", error_);
      return false;
    }
    auto u32 = [&](size_t o) { uint32_t v; std::memcpy(&v, data.data() + o, 4); return v; };
    if (u32(4) != 1) { error_ = "the shader file has an unknown version"; WARN("[lsfg] ", error_); return false; }
    uint32_t count = u32(8);
    size_t o = 12;
    for (uint32_t i = 0; i < count; i++) {
      if (o + 8 > data.size()) break;
      uint32_t id = u32(o), n = u32(o + 4);
      o += 8;
      if (o + n > data.size()) break;
      blobs_[id].assign(data.begin() + o, data.begin() + o + n);
      o += n;
    }
    Logger::info(std::format("[lsfg] {} shaders loaded", blobs_.size()));
    return !blobs_.empty();
  }
  const std::vector<uint8_t> *find(uint32_t id) const {
    auto it = blobs_.find(id);
    return it == blobs_.end() ? nullptr : &it->second;
  }
private:
public:
  std::string error_;
private:
  std::map<uint32_t, std::vector<uint8_t>> blobs_;
};

/// Resource ids in Lossless.dll: the 3.1 "quality" layout and the lighter "performance" one (fewer, smaller intermediate pictures; the same chain of passes).
struct Ids {
  uint32_t mip, gen;
  uint32_t alpha[4], beta[5], gamma[5], delta[10];
};
inline constexpr Ids kQuality{255, 256, {267, 268, 269, 270}, {275, 276, 277, 278, 279}, {257, 259, 260, 261, 262}, {257, 263, 264, 265, 266, 258, 271, 272, 273, 274}};
inline constexpr Ids kPerformance{255, 256, {290, 291, 292, 293}, {298, 299, 300, 301, 302}, {280, 282, 283, 284, 285}, {280, 286, 287, 288, 289, 281, 294, 295, 296, 297}};

struct ConstantBuffer { // read back out of the shaders' own reflection: InputOffset, FirstIter, FirstIterS, AdvancedColorKind, HdrSupport, ResolutionInvScale, Timestamp, UiThreshold
  uint32_t inputOffset[2];
  uint32_t firstIter, firstIterS, advancedColorKind, hdrSupport;
  float resolutionInvScale, timestamp, uiThreshold;
  uint32_t pad[3];
};
static_assert(sizeof(ConstantBuffer) == 48);

/// The shader objects, kept for the life of the device: building the passes again (a setting changed) must not make the engine convert and compile all of them once more.
inline std::map<ID3D11Device *, std::map<uint32_t, Ptr<ID3D11ComputeShader>>> &shaderCache() {
  static std::map<ID3D11Device *, std::map<uint32_t, Ptr<ID3D11ComputeShader>>> c;
  return c;
}

struct Img {
  Ptr<ID3D11Texture2D> tex;
  Ptr<ID3D11ShaderResourceView> srv;
  Ptr<ID3D11UnorderedAccessView> uav;
  UINT w = 0, h = 0;
};
using Imgs = std::vector<Img>;

class FrameGen {
public:
  FrameGen(ID3D11Device *dev, ID3D11DeviceContext4 *imm, UINT width, UINT height, DXGI_FORMAT format, uint32_t generated, float flowDivisor, bool performance)
      : dev_(dev), imm_(imm), w_(width), h_(height), fmt_(format), n_(std::max(1u, generated)), flowDiv_(flowDivisor), perf_(performance), id_(performance ? kPerformance : kQuality) {
    ok_ = build();
    if (!ok_) {
      if (error_.empty()) error_ = "a picture or sampler could not be created (" + stage_ + ")";
      Logger::info("[lsfg] could not be set up: " + error_);
    }
  }
  bool ok() const { return ok_; }
  const std::string &error() const { return error_; }
  float flowDivisor() const { return flowDiv_; }
  UINT width() const { return w_; }
  UINT height() const { return h_; }
  DXGI_FORMAT format() const { return fmt_; }
  /// The format of the pictures made (the game's own, except for an sRGB back buffer: 16-bit floats).
  DXGI_FORMAT generatedFormat() const { return genFmt_; }
  uint32_t generated() const { return n_; }

  /// Feeds the game's frame in. When `generate` and enough history is there, the in-between frames are made as well; returns how many (their textures are in `out`).
  /// Everything is recorded on a deferred context and replayed on the game's own with its state put back.
  size_t run(ID3D11Resource *backbuffer, bool generate, std::vector<ID3D11Texture2D *> &out) {
    out.clear();
    if (!ok_) return 0;
    uint64_t f = frame_;
    ID3D11DeviceContext *c = def_.get();
    prevSrv_ = prevUav_ = 0;
    c->CopyResource(in_[f % 2].tex.get(), backbuffer);
    mipmaps(c, f);
    for (int i = 6; i >= 0; i--) alpha(c, i, f);
    beta(c, f);
    bool made = false;
    if (generate && history_ >= 2) {
      for (uint32_t p = 0; p < n_; p++) {
        for (int i = 0; i < 7; i++) {
          gamma(c, i, f, p);
          if (i >= 4) delta(c, i - 4, f, p);
        }
        generateFrame(c, f, p);
        out.push_back(gen_[p].tex.get());
      }
      made = true;
    }
    Ptr<ID3D11CommandList> cl;
    if (FAILED(c->FinishCommandList(FALSE, cl.put()))) {
      Logger::info("[lsfg] FinishCommandList failed");
      ok_ = false;
      error_ = "the engine could not finish the command list";
      out.clear();
      return 0;
    }
    imm_->ExecuteCommandList(cl.get(), TRUE);
    frame_++;
    if (history_ < 3) history_++;
    return made ? out.size() : 0;
  }

  /// A frame was skipped (the game ran too fast to show two frames): the motion history is no longer one frame apart.
  void breakHistory() { history_ = 0; }

private:
  // MARK: building

  bool img(Img &i, UINT w, UINT h, DXGI_FORMAT f, UINT bind) {
    w = std::max(1u, w); h = std::max(1u, h);
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = f; d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = bind;
    if (FAILED(dev_->CreateTexture2D(&d, nullptr, i.tex.put()))) return false;
    if (bind & D3D11_BIND_SHADER_RESOURCE)
      if (FAILED(dev_->CreateShaderResourceView(i.tex.get(), nullptr, i.srv.put()))) return false;
    if (bind & D3D11_BIND_UNORDERED_ACCESS)
      if (FAILED(dev_->CreateUnorderedAccessView(i.tex.get(), nullptr, i.uav.put()))) return false;
    i.w = w; i.h = h;
    return true;
  }
  bool work(Img &i, UINT w, UINT h, DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM) {
    return img(i, w, h, f, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
  }
  bool works(Imgs &v, size_t n, UINT w, UINT h, DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM) {
    v.assign(n, Img());
    for (auto &i : v) if (!work(i, w, h, f)) return false;
    return true;
  }

  ID3D11SamplerState *sampler(int kind) { return samplers_[kind].get(); }
  bool makeSampler(int kind, D3D11_TEXTURE_ADDRESS_MODE mode, float border) {
    D3D11_SAMPLER_DESC d{};
    d.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    d.AddressU = d.AddressV = d.AddressW = mode;
    d.ComparisonFunc = D3D11_COMPARISON_NEVER;
    d.MaxLOD = D3D11_FLOAT32_MAX;
    d.MaxAnisotropy = 1;
    d.BorderColor[0] = d.BorderColor[1] = d.BorderColor[2] = d.BorderColor[3] = border;
    return SUCCEEDED(dev_->CreateSamplerState(&d, samplers_[kind].put()));
  }

  ID3D11Buffer *cbuf(float ts, bool firstIter = false, bool firstIterS = false) {
    auto key = std::make_tuple(ts, firstIter, firstIterS);
    auto it = cbufs_.find(key);
    if (it != cbufs_.end()) return it->second.get();
    ConstantBuffer cb{};
    cb.firstIter = firstIter; cb.firstIterS = firstIterS;
    cb.advancedColorKind = hdr_ ? 2u : 0u; cb.hdrSupport = hdr_ ? 1u : 0u;
    cb.resolutionInvScale = flowDiv_; cb.timestamp = ts; cb.uiThreshold = 0.5f;
    D3D11_BUFFER_DESC d{};
    d.ByteWidth = sizeof cb; d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA sd{&cb, 0, 0};
    Ptr<ID3D11Buffer> b;
    if (FAILED(dev_->CreateBuffer(&d, &sd, b.put()))) return nullptr;
    return (cbufs_[key] = b).get();
  }

  ID3D11ComputeShader *shader(uint32_t id) {
    auto &cache = shaderCache()[dev_];
    auto it = cache.find(id);
    if (it != cache.end()) return it->second.get();
    auto *blob = ShaderStore::get().find(id);
    if (!blob) { error_ = std::format("shader {} is not in the shader file", id); return nullptr; }
    Ptr<ID3D11ComputeShader> s;
    if (FAILED(dev_->CreateComputeShader(blob->data(), blob->size(), nullptr, s.put()))) {
      error_ = std::format("the engine refused shader {}", id);
      return nullptr;
    }
    return (cache[id] = s).get();
  }

  static UINT half(UINT v) { return std::max(1u, (v + 1) >> 1); }

  bool build() {
    auto t0 = std::chrono::steady_clock::now();
    stage_ = "shader file";
    if (!ShaderStore::get().load()) { error_ = ShaderStore::get().error_; return false; }
    DXGI_FORMAT f = fmt_;
    // An sRGB back buffer (Unity games, mostly) is read through its sRGB view, which hands the passes linear light, and the pictures they make are kept in 16-bit floats (an 8-bit
    // linear picture would band in the shadows). The presenter treats a source texture as sRGB-encoded only by the swap chain's format and encodes what it samples, so linear
    // floats come out right through the same pipeline as the game's own frame.
    srgb_ = f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    if (f != DXGI_FORMAT_R8G8B8A8_UNORM && f != DXGI_FORMAT_B8G8R8A8_UNORM && f != DXGI_FORMAT_R10G10B10A2_UNORM && f != DXGI_FORMAT_R16G16B16A16_FLOAT && !srgb_) {
      error_ = std::format("the game's back buffer format ({}) is not supported", (int)f);
      return false;
    }
    genFmt_ = srgb_ ? DXGI_FORMAT_R16G16B16A16_FLOAT : f;
    hdr_ = f == DXGI_FORMAT_R16G16B16A16_FLOAT;
    // how many intermediate pictures each pass works with (the performance layout has fewer)
    const size_t a1 = perf_ ? 1 : 2, a3 = perf_ ? 2 : 4;   // alpha: first two stages / last two stages
    n1_ = perf_ ? 3 : 4; n2_ = perf_ ? 2 : 4; nm_ = perf_ ? 1 : 2;   // gamma and delta: first temporaries / second temporaries and the middle stages / delta's last stages
    stage_ = "deferred context";
    Ptr<ID3D11DeviceContext> d;
    if (FAILED(dev_->CreateDeferredContext(0, d.put()))) return false;
    def_ = d;
    stage_ = "samplers";
    if (!makeSampler(0, D3D11_TEXTURE_ADDRESS_BORDER, 0.0f) || !makeSampler(1, D3D11_TEXTURE_ADDRESS_BORDER, 1.0f) || !makeSampler(2, D3D11_TEXTURE_ADDRESS_CLAMP, 0.0f))
      return false;
    stage_ = "history pictures";
    for (auto &i : in_) if (!img(i, w_, h_, f, D3D11_BIND_SHADER_RESOURCE)) return false;
    stage_ = std::format("output pictures (format {} as an unordered-access view)", (int)f);
    for (uint32_t p = 0; p < n_; p++) {
      gen_.emplace_back();
      if (!img(gen_.back(), w_, h_, genFmt_, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS)) return false;
    }
    UINT fw = std::max(1u, (UINT)(w_ / flowDiv_)), fh = std::max(1u, (UINT)(h_ / flowDiv_));
    flowW_ = fw; flowH_ = fh;
    stage_ = "motion pictures";
    for (int i = 0; i < 7; i++)
      if (!work(mip_[i], fw >> i, fh >> i, DXGI_FORMAT_R8_UNORM)) return false;
    for (int i = 0; i < 7; i++) {
      Alpha &a = alpha_[i];
      UINT ew = std::max(1u, fw >> i), eh = std::max(1u, fh >> i);
      UINT hw = half(ew), hh = half(eh), qw = half(hw), qh = half(hh);
      a.half = {hw, hh}; a.quarter = {qw, qh};
      if (!works(a.t1, a1, hw, hh) || !works(a.t2, a1, hw, hh) || !works(a.t3, a3, qw, qh)) return false;
      for (int s = 0; s < 3; s++) if (!works(a.out[s], a3, qw, qh)) return false;
    }
    Beta &b = beta_;
    UINT bw = alpha_[0].quarter.first, bh = alpha_[0].quarter.second;
    b.ext = {bw, bh};
    if (!works(b.t1, 2, bw, bh) || !works(b.t2, 2, bw, bh)) return false;
    b.out.assign(6, Img());
    for (int k = 0; k < 6; k++) if (!work(b.out[k], bw >> k, bh >> k, DXGI_FORMAT_R8_UNORM)) return false;
    for (int i = 0; i < 7; i++) {
      Gamma &g = gamma_[i];
      g.ext = alpha_[6 - i].quarter;
      if (!works(g.t1, n1_, g.ext.first, g.ext.second) || !works(g.t2, n2_, g.ext.first, g.ext.second)) return false;
      if (!work(g.out, g.ext.first, g.ext.second, DXGI_FORMAT_R16G16B16A16_FLOAT)) return false;
    }
    for (int k = 0; k < 3; k++) {
      Delta &d2 = delta_[k];
      d2.ext = alpha_[6 - (k + 4)].quarter;
      if (!works(d2.t1, n1_, d2.ext.first, d2.ext.second) || !works(d2.t2, n2_, d2.ext.first, d2.ext.second)) return false;
      if (!work(d2.out1, d2.ext.first, d2.ext.second, DXGI_FORMAT_R16G16B16A16_FLOAT) || !work(d2.out2, d2.ext.first, d2.ext.second, DXGI_FORMAT_R16G16B16A16_FLOAT)) return false;
    }
    // every shader up front, so a missing or refused one is known before the first frame
    stage_ = "shaders";
    for (uint32_t id : {id_.mip, id_.gen})
      if (!shader(id)) return false;
    for (uint32_t id : id_.alpha) if (!shader(id)) return false;
    for (uint32_t id : id_.beta) if (!shader(id)) return false;
    for (uint32_t id : id_.gamma) if (!shader(id)) return false;
    for (uint32_t id : id_.delta) if (!shader(id)) return false;
    Logger::info(std::format("[lsfg] ready in {:.0f} ms: {}x{} format {}, {} layout, motion search {}x{}, {} generated per frame", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(), w_, h_, (int)f, perf_ ? "performance" : "quality", fw, fh, n_));
    return true;
  }

  // MARK: recording

  using Srvs = std::vector<ID3D11ShaderResourceView *>;
  using Uavs = std::vector<ID3D11UnorderedAccessView *>;

  static void add(Srvs &v, const Img &i) { v.push_back(i.srv.get()); }
  static void add(Srvs &v, const Imgs &a, size_t n = ~size_t(0)) { for (size_t i = 0; i < a.size() && i < n; i++) v.push_back(a[i].srv.get()); }
  static void add(Uavs &v, const Img &i) { v.push_back(i.uav.get()); }
  static void add(Uavs &v, const Imgs &a, size_t n = ~size_t(0)) { for (size_t i = 0; i < a.size() && i < n; i++) v.push_back(a[i].uav.get()); }

  void dispatch(ID3D11DeviceContext *c, uint32_t id, ID3D11Buffer *cb, std::initializer_list<int> smp, const Srvs &srv, const Uavs &uav, UINT gx, UINT gy) {
    ID3D11ShaderResourceView *s[16] = {};
    ID3D11UnorderedAccessView *u[8] = {};
    ID3D11SamplerState *ss[2] = {};
    UINT counts[8];
    for (auto &x : counts) x = ~0u;
    for (size_t i = 0; i < srv.size() && i < 16; i++) s[i] = srv[i];
    for (size_t i = 0; i < uav.size() && i < 8; i++) u[i] = uav[i];
    int k = 0;
    for (int kind : smp) ss[k++] = sampler(kind);
    // only as many slots as are needed now or were used by the dispatch before (those have to be cleared): every slot set costs the engine work
    size_t ns = std::max(std::min<size_t>(srv.size(), 16), prevSrv_), nu = std::max(std::min<size_t>(uav.size(), 8), prevUav_);
    prevSrv_ = std::min<size_t>(srv.size(), 16); prevUav_ = std::min<size_t>(uav.size(), 8);
    c->CSSetShader(shader(id), nullptr, 0);
    c->CSSetConstantBuffers(0, 1, &cb);
    c->CSSetSamplers(0, (UINT)k, ss);
    if (ns) c->CSSetShaderResources(0, (UINT)ns, s);
    if (nu) c->CSSetUnorderedAccessViews(0, (UINT)nu, u, counts);
    c->Dispatch(gx, gy, 1);
  }

  static UINT groups(UINT v, int shift) { return (v + (1u << shift) - 1) >> shift; }

  void mipmaps(ID3D11DeviceContext *c, uint64_t f) {
    Srvs s; add(s, in_[f % 2]);
    Uavs u; for (auto &m : mip_) add(u, m);
    dispatch(c, id_.mip, cbuf(0.0f), {0}, s, u, groups(flowW_, 6), groups(flowH_, 6));
  }

  void alpha(ID3D11DeviceContext *c, int lvl, uint64_t f) {
    Alpha &a = alpha_[lvl];
    UINT hx = groups(a.half.first, 3), hy = groups(a.half.second, 3), qx = groups(a.quarter.first, 3), qy = groups(a.quarter.second, 3);
    { Srvs s; add(s, mip_[lvl]); Uavs u; add(u, a.t1); dispatch(c, id_.alpha[0], nullptr, {0}, s, u, hx, hy); }
    { Srvs s; add(s, a.t1); Uavs u; add(u, a.t2); dispatch(c, id_.alpha[1], nullptr, {0}, s, u, hx, hy); }
    { Srvs s; add(s, a.t2); Uavs u; add(u, a.t3); dispatch(c, id_.alpha[2], nullptr, {0}, s, u, qx, qy); }
    { Srvs s; add(s, a.t3); Uavs u; add(u, a.out[f % 3]); dispatch(c, id_.alpha[3], nullptr, {0}, s, u, qx, qy); }
  }

  void beta(ID3D11DeviceContext *c, uint64_t f) {
    Beta &b = beta_;
    auto &hist = alpha_[0].out;
    UINT i = (UINT)(f % 3);
    UINT x = groups(b.ext.first, 3), y = groups(b.ext.second, 3);
    { Srvs s; add(s, hist[(i + 1) % 3]); add(s, hist[(i + 2) % 3]); add(s, hist[i % 3]); Uavs u; add(u, b.t1); dispatch(c, id_.beta[0], nullptr, {1}, s, u, x, y); }
    { Srvs s; add(s, b.t1); Uavs u; add(u, b.t2); dispatch(c, id_.beta[1], nullptr, {0}, s, u, x, y); }
    { Srvs s; add(s, b.t2); Uavs u; add(u, b.t1); dispatch(c, id_.beta[2], nullptr, {0}, s, u, x, y); }
    { Srvs s; add(s, b.t1); Uavs u; add(u, b.t2); dispatch(c, id_.beta[3], nullptr, {0}, s, u, x, y); }
    { Srvs s; add(s, b.t2); Uavs u; add(u, b.out); dispatch(c, id_.beta[4], cbuf(0.5f), {0}, s, u, groups(b.ext.first, 5), groups(b.ext.second, 5)); }
  }

  float stamp(uint32_t p) const { return (float)(p + 1) / (float)(n_ + 1); }

  void gamma(ID3D11DeviceContext *c, int i, uint64_t f, uint32_t p) {
    Gamma &g = gamma_[i];
    auto &hist = alpha_[6 - i].out;
    UINT fi = (UINT)(f % 3);
    UINT x = groups(g.ext.first, 3), y = groups(g.ext.second, 3);
    const Img *opt = i == 0 ? nullptr : &gamma_[i - 1].out;
    const Img &in2 = beta_.out[std::min(6 - i, 5)];
    ID3D11Buffer *cb = cbuf(stamp(p), i == 0);
    { Srvs s; add(s, hist[(fi + 2) % 3]); add(s, hist[fi % 3]); if (opt) add(s, *opt);
      Uavs u; add(u, g.t1, 3); dispatch(c, id_.gamma[0], cb, {1, 2}, s, u, x, y); }
    { Srvs s; add(s, g.t1, 3); Uavs u; add(u, g.t2); dispatch(c, id_.gamma[1], nullptr, {0}, s, u, x, y); }
    { Srvs s; add(s, g.t2); Uavs u; add(u, g.t1, n2_); dispatch(c, id_.gamma[2], nullptr, {0}, s, u, x, y); }
    { Srvs s; add(s, g.t1, n2_); Uavs u; add(u, g.t2); dispatch(c, id_.gamma[3], nullptr, {0}, s, u, x, y); }
    { Srvs s; add(s, g.t2); if (opt) add(s, *opt); else s.push_back(nullptr); add(s, in2);
      Uavs u; add(u, g.out); dispatch(c, id_.gamma[4], cb, {0, 2}, s, u, x, y); }
  }

  void delta(ID3D11DeviceContext *c, int k, uint64_t f, uint32_t p) {
    Delta &d = delta_[k];
    int i = k + 4;
    auto &hist = alpha_[6 - i].out;
    UINT fi = (UINT)(f % 3);
    UINT x = groups(d.ext.first, 3), y = groups(d.ext.second, 3);
    const Img *opt1 = k == 0 ? nullptr : &gamma_[i - 1].out;
    const Img *opt2 = k == 0 ? nullptr : &delta_[k - 1].out1;
    const Img *opt3 = k == 0 ? nullptr : &delta_[k - 1].out2;
    const Img &in2 = beta_.out[6 - i];
    ID3D11Buffer *cb = cbuf(stamp(p), false, k == 0);
    auto optSrv = [&](Srvs &s, const Img *o) { s.push_back(o ? o->srv.get() : nullptr); };
    { Srvs s; add(s, hist[(fi + 2) % 3]); add(s, hist[fi % 3]); optSrv(s, opt1);
      Uavs u; add(u, d.t1, 3); dispatch(c, id_.delta[0], cb, {1, 2}, s, u, x, y); }
    { Srvs s; add(s, d.t1, 3); Uavs u; add(u, d.t2); dispatch(c, id_.delta[1], nullptr, {0}, s, u, x, y); }
    { Srvs s; add(s, d.t2); Uavs u; add(u, d.t1, n2_); dispatch(c, id_.delta[2], nullptr, {0}, s, u, x, y); }
    { Srvs s; add(s, d.t1, n2_); Uavs u; add(u, d.t2); dispatch(c, id_.delta[3], nullptr, {0}, s, u, x, y); }
    { Srvs s; add(s, d.t2); optSrv(s, opt1); add(s, in2);
      Uavs u; add(u, d.out1); dispatch(c, id_.delta[4], cb, {0, 2}, s, u, x, y); }
    { Srvs s; add(s, hist[(fi + 2) % 3]); add(s, hist[fi % 3]); optSrv(s, opt1); optSrv(s, opt2);
      Uavs u; add(u, d.t2, nm_); dispatch(c, id_.delta[5], cb, {1, 2}, s, u, x, y); }
    { Srvs s; add(s, d.t2, nm_); Uavs u; add(u, d.t1, nm_); dispatch(c, id_.delta[6], nullptr, {0}, s, u, x, y); }
    { Srvs s; add(s, d.t1, nm_); Uavs u; add(u, d.t2, nm_); dispatch(c, id_.delta[7], nullptr, {0}, s, u, x, y); }
    { Srvs s; add(s, d.t2, nm_); Uavs u; add(u, d.t1, nm_); dispatch(c, id_.delta[8], nullptr, {0}, s, u, x, y); }
    { Srvs s; add(s, d.t1, nm_); optSrv(s, opt3);
      Uavs u; add(u, d.out2); dispatch(c, id_.delta[9], cb, {0, 2}, s, u, x, y); }
  }

  void generateFrame(ID3D11DeviceContext *c, uint64_t f, uint32_t p) {
    const Img &img0 = in_[0], &img1 = in_[1];
    bool even = f % 2 == 0;
    Srvs s;
    add(s, even ? img1 : img0); add(s, even ? img0 : img1);
    add(s, gamma_[6].out); add(s, delta_[2].out1); add(s, delta_[2].out2);
    Uavs u; add(u, gen_[p]);
    dispatch(c, id_.gen, cbuf(stamp(p)), {0, 2}, s, u, groups(w_, 4), groups(h_, 4));
  }

  struct Alpha {
    Imgs t1, t2, t3;
    std::array<Imgs, 3> out;
    std::pair<UINT, UINT> half, quarter;
  };
  struct Beta {
    Imgs t1, t2;
    Imgs out;
    std::pair<UINT, UINT> ext;
  };
  struct Gamma {
    Imgs t1, t2;
    Img out;
    std::pair<UINT, UINT> ext;
  };
  struct Delta {
    Imgs t1, t2;
    Img out1, out2;
    std::pair<UINT, UINT> ext;
  };

  ID3D11Device *dev_;
  ID3D11DeviceContext4 *imm_;
  Ptr<ID3D11DeviceContext> def_;
  UINT w_, h_;
  DXGI_FORMAT fmt_;
  uint32_t n_;
  float flowDiv_;
  bool perf_;
  const Ids &id_;
  size_t n1_ = 4, n2_ = 4, nm_ = 2, prevSrv_ = 0, prevUav_ = 0;
  UINT flowW_ = 0, flowH_ = 0;
  bool hdr_ = false, ok_ = false, srgb_ = false;
  DXGI_FORMAT genFmt_ = DXGI_FORMAT_UNKNOWN;
  std::string error_, stage_;
  uint64_t frame_ = 0;
  int history_ = 0;
  std::array<Img, 2> in_;
  std::vector<Img> gen_;
  std::array<Img, 7> mip_;
  std::array<Alpha, 7> alpha_;
  Beta beta_;
  std::array<Gamma, 7> gamma_;
  std::array<Delta, 3> delta_;
  Ptr<ID3D11SamplerState> samplers_[3];
  std::map<std::tuple<float, bool, bool>, Ptr<ID3D11Buffer>> cbufs_;
};

} // namespace dxmt::lsfg
