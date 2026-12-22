// SPDX-License-Identifier: GPL-2.0-or-later
//
// A sketch of a drm_hwcomposer backend that merges the layers with etnablit and
// gives the display one buffer. Written against drm_hwcomposer af35ba1 (Dec 2026).
// It has been compiled against those headers, but never run on Android.
//
// The planner decides what etnablit can draw. The commit sink draws it, just before
// the normal KMS commit, and passes the GPU's fence on to the display.

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <memory>
#include <vector>

#include <drm/drm_fourcc.h>

#include "backend/BackendManager.h"
#include "backend/GenericBackend.h"
#include "compositor/ICompositorDisplay.h"
#include "compositor/LayerToPlaneJoiningPlan.h"
#include "drm/DrmAtomicCommitSink.h"
#include "drm/DrmDevice.h"
#include "drm/DrmDisplayPipeline.h"
#include "drm/DrmFbImporter.h"
#include "etnablit.h"

namespace android::drm_hwcomposer {
namespace {

// The buffers of one display
struct Screen {
  uint32_t width = 0, height = 0;
  // Two are enough: HwcDisplay waits for the last frame to be on the screen before it
  // commits the next one, so by then the other buffer is free.
  std::array<LayerData, 2> images;
  size_t next = 0;

  bool Resize(const DrmDisplayPipeline &pipe, uint32_t w, uint32_t h) {
    if (w == width && h == height)
      return true;
    width = height = 0;
    for (LayerData &image : images) {
      image = {};
      image.bi = pipe.device->CreateDumbBuffer(w, h, DRM_FORMAT_XRGB8888);
      if (!image.bi)
        return false;
      image.fb = pipe.importer->GetOrCreateFbId(&*image.bi);
      if (!image.fb)
        return false;
    }
    width = w;
    height = h;
    return true;
  }
};

// Shared by the backend, its planners and its commit sink
struct Compositor {
  etnablit *eb = nullptr;
  std::map<const AtomicStateManager *, Screen> screens;

  ~Compositor() {
    if (eb != nullptr)
      etnablit_close(eb);
  }
};

etnablit_buffer ToBuffer(const BufferInfo &bi) {
  etnablit_buffer b = {};
  b.width = bi.width;
  b.height = bi.height;
  b.format = bi.format;
  b.modifier = bi.modifiers[0];
  for (int i = 0; i < 3; i++) {
    b.fd[i] = bi.prime_fds[i];
    b.offset[i] = bi.offsets[i];
    b.pitch[i] = bi.pitches[i];
  }
  return b;
}

// Android and etnablit agree on transforms: flips first, then clockwise
etnablit_layer ToLayer(const LayerData &data, const etnablit_buffer *buffer, const Screen &screen) {
  etnablit_layer l = {};
  l.buffer = buffer;
  l.alpha = std::lround(std::clamp(data.pi.alpha, 0.F, 1.F) * 255);
  l.acquire_fence = data.acquire_fence ? *data.acquire_fence : -1;
  l.dst = {0, 0, static_cast<int32_t>(screen.width), static_cast<int32_t>(screen.height)};
  if (const auto &r = data.pi.display_frame.i_rect)
    l.dst = {r->left, r->top, r->right, r->bottom};
  l.transform = (data.pi.transform.hflip ? ETNABLIT_FLIP_X : 0) |
                (data.pi.transform.vflip ? ETNABLIT_FLIP_Y : 0) |
                (data.pi.transform.rotate90 ? ETNABLIT_ROT_90 : 0);
  l.blend = ETNABLIT_BLEND_PREMULTIPLIED;

  if (buffer == nullptr) {
    const SolidColor c = data.solid_color.value_or(SolidColor{0, 0, 0, 0});
    auto byte = [](float v) -> uint32_t { return std::lround(std::clamp(v, 0.F, 1.F) * 255); };
    l.color = byte(c.a) << 24 | byte(c.r) << 16 | byte(c.g) << 8 | byte(c.b);
    return l;
  }

  l.crop = {0, 0, static_cast<float>(buffer->width), static_cast<float>(buffer->height)};
  if (const auto &r = data.pi.source_crop.f_rect)
    l.crop = {r->left, r->top, r->right, r->bottom};
  if (data.bi->blend_mode == BufferBlendMode::kNone)
    l.blend = ETNABLIT_BLEND_NONE;
  else if (data.bi->blend_mode == BufferBlendMode::kCoverage)
    l.blend = ETNABLIT_BLEND_COVERAGE;

  const bool full = data.bi->sample_range == BufferSampleRange::kFullRange;
  switch (data.bi->color_encoding) {
    case BufferColorEncoding::kUndefined:
    case BufferColorEncoding::kItuRec601:
      l.yuv = full ? ETNABLIT_YUV_OTHER : ETNABLIT_BT601_LIMITED;
      break;
    case BufferColorEncoding::kItuRec709:
      l.yuv = full ? ETNABLIT_YUV_OTHER : ETNABLIT_BT709_LIMITED;
      break;
    default:
      l.yuv = ETNABLIT_YUV_OTHER;
  }
  return l;
}

// An etnablit frame made from HWC layers
struct Frame {
  etnablit_buffer target;
  std::vector<etnablit_buffer> buffers;
  std::vector<etnablit_layer> layers;

  Frame(const Screen &screen, const std::vector<const LayerData *> &data)
      : target(ToBuffer(*screen.images[screen.next].bi)) {
    buffers.reserve(data.size());  // the layers point into it
    for (const LayerData *d : data) {
      if (d->bi)
        buffers.push_back(ToBuffer(*d->bi));
      layers.push_back(ToLayer(*d, d->bi ? &buffers.back() : nullptr, screen));
    }
  }
  etnablit_frame Get() const {
    return {&target, 0xff000000, layers.data(), static_cast<uint32_t>(layers.size())};
  }
};

class EtnablitPlanner : public CompositionPlanner {
 public:
  EtnablitPlanner(std::shared_ptr<Compositor> c, DrmDisplayPipeline *pipe)
      : compositor_(std::move(c)), pipe_(pipe), key_(pipe->atomic_state_manager.get()) {
  }
  ~EtnablitPlanner() override {
    compositor_->screens.erase(key_);
  }

  ValidationResult ValidateDisplay(const ICompositorDisplay *display) override {
    const auto layers = display->GetOrderLayersByZPos();
    Screen &screen = compositor_->screens[key_];
    const auto [width, height] = display->GetSize();
    // The engine cannot apply a colour matrix or convert between colour spaces
    if (layers.empty() || layers.size() > ETNABLIT_MAX_LAYERS || display->CtmByGpu() ||
        LayersUseDifferentColorGamuts(layers) || !screen.Resize(*pipe_, width, height))
      return {GetFlattenedComposition(layers, FlattenReason::kNone)};

    std::vector<const LayerData *> data;
    for (const HwcLayer *layer : layers)
      data.push_back(&layer->GetLayerData());
    const Frame frame(screen, data);
    const etnablit_frame f = frame.Get();
    std::vector<etnablit_verdict> verdicts(layers.size());
    etnablit_can_compose(compositor_->eb, &f, verdicts.data());

    // SurfaceFlinger draws its layers into one buffer, so everything between the first
    // and the last of them has to go there as well.
    size_t first = layers.size(), last = 0;
    for (size_t i = 0; i < layers.size(); i++) {
      if (verdicts[i] == ETNABLIT_OK && Supported(*layers[i]))
        continue;
      first = std::min(first, i);
      last = i;
    }
    if (first == 0 && last == layers.size() - 1)
      return {GetFlattenedComposition(layers, FlattenReason::kNone)};

    ValidatedComposition result;
    auto plan = std::make_shared<LayerToPlaneJoiningPlan>();
    // An entry without a plane is for etnablit. See EtnablitCommitSink.
    auto add = [&](LayerData d) {
      const int z = static_cast<int>(plan->plan.size());
      plan->plan.emplace_back(std::move(d), nullptr, z);
    };
    for (size_t i = 0; i < layers.size(); i++) {
      if (i >= first && i <= last) {
        result.composition_types[layers[i]] = CompositionType::kClient;
        if (i == first) {
          // HwcDisplay puts the real client buffer in this entry before the commit
          plan->client_z_order = static_cast<int>(plan->plan.size());
          add(display->GetClientLayer().GetLayerData());
        }
        continue;
      }
      result.composition_types[layers[i]] =
          layers[i]->GetSfType() == CompositionType::kSolidColor ? CompositionType::kSolidColor
                                                                 : CompositionType::kDevice;
      add(*data[i]);
    }
    result.composition_plan = std::move(plan);
    return {std::move(result)};
  }

 private:
  static bool Supported(const HwcLayer &layer) {
    const LayerData &d = layer.GetLayerData();
    switch (layer.GetSfType()) {
      case CompositionType::kDevice:
      case CompositionType::kCursor:
        return d.bi.has_value() && d.transfer_func != TransferFunction::kPq &&
               d.transfer_func != TransferFunction::kHlg;
      case CompositionType::kSolidColor:
        return d.solid_color.has_value() && !d.bi;
      default:  // SurfaceFlinger asked to draw it, or it is something special
        return false;
    }
  }

  std::shared_ptr<Compositor> compositor_;
  DrmDisplayPipeline *pipe_;
  const AtomicStateManager *key_;
};

class EtnablitCommitSink : public DrmAtomicCommitSink {
 public:
  using Args = std::vector<std::pair<AtomicStateManager *, AtomicCommitArgs>>;
  using Results = std::vector<std::pair<AtomicStateManager *, AtomicCommitResult>>;
  // The planner's display pipelines know their primary planes, but the sink does not
  using PlaneMap = std::map<const AtomicStateManager *, std::weak_ptr<BindingOwner<DrmPlane>>>;

  EtnablitCommitSink(std::shared_ptr<Compositor> c, std::shared_ptr<PlaneMap> planes)
      : compositor_(std::move(c)), planes_(std::move(planes)) {
  }

  CommitStatus TestAtomicCommit(const Args &args) const override {
    Args merged = args;
    for (auto &[manager, arg] : merged)
      if (IsOurs(arg) && !Merge(manager, arg, /*draw=*/false))
        return CommitStatus::InternalFailure();
    return DrmAtomicCommitSink::TestAtomicCommit(merged);
  }

  CommitStatusOr<Results> ExecuteAtomicCommit(const Args &args) const override {
    Args merged = args;
    std::vector<Screen *> drawn;
    for (auto &[manager, arg] : merged) {
      if (!IsOurs(arg))
        continue;
      if (!Merge(manager, arg, /*draw=*/true))
        return CommitStatusOr<Results>(CommitStatus::InternalFailure());
      drawn.push_back(&compositor_->screens[manager]);
    }
    auto result = DrmAtomicCommitSink::ExecuteAtomicCommit(merged);
    if (result.IsSuccess())
      for (Screen *screen : drawn)
        screen->next ^= 1;
    return result;
  }

 private:
  static bool IsOurs(const AtomicCommitArgs &arg) {
    return arg.composition && !arg.composition->plan.empty() &&
           !arg.composition->plan.front().plane;
  }

  // Replaces the layers by the screen buffer
  bool Merge(const AtomicStateManager *manager, AtomicCommitArgs &arg, bool draw) const {
    const auto screen = compositor_->screens.find(manager);
    const auto plane = planes_->find(manager);
    if (screen == compositor_->screens.end() || plane == planes_->end())
      return false;
    LayerData image = screen->second.images[screen->second.next];
    auto primary = plane->second.lock();
    if (!image.bi || !primary)
      return false;

    if (draw) {
      std::vector<const LayerData *> data;
      for (const auto &joining : arg.composition->plan)
        data.push_back(&joining.layer);
      const Frame frame(screen->second, data);
      const etnablit_frame f = frame.Get();
      int done = -1;
      if (etnablit_compose(compositor_->eb, &f, &done) != 0)
        return false;
      image.acquire_fence = MakeSharedFd(done);  // the display waits for the GPU
    }
    auto plan = std::make_shared<LayerToPlaneJoiningPlan>();
    plan->plan.emplace_back(std::move(image), std::move(primary), 0);
    arg.composition = std::move(plan);
    return true;
  }

  std::shared_ptr<Compositor> compositor_;
  std::shared_ptr<PlaneMap> planes_;
};

class EtnablitBackend : public GenericBackend {
 public:
  explicit EtnablitBackend(DrmDevice &drm) : GenericBackend(drm) {
    etnablit_open(nullptr, &compositor_->eb);  // eb stays null if there is no GPU
  }

  std::unique_ptr<DrmDisplayPipeline> CreatePipeline(DrmConnector &connector) override {
    auto pipe = GenericBackend::CreatePipeline(connector);
    if (pipe && compositor_->eb != nullptr) {
      (*planes_)[pipe->atomic_state_manager.get()] = pipe->primary_plane;
      pipe->planner = std::make_unique<EtnablitPlanner>(compositor_, pipe.get());
    }
    return pipe;
  }

  std::unique_ptr<AtomicCommitSink> CreateAtomicCommitSink() override {
    return std::make_unique<EtnablitCommitSink>(compositor_, planes_);
  }

 private:
  std::shared_ptr<Compositor> compositor_ = std::make_shared<Compositor>();
  std::shared_ptr<EtnablitCommitSink::PlaneMap>
      planes_ = std::make_shared<EtnablitCommitSink::PlaneMap>();
};

// The name of the display's DRM driver, so that it is chosen automatically
const BackendManager::RegisterBackend<EtnablitBackend> kRegisterEtnablit("mmp");

}  // namespace
}  // namespace android::drm_hwcomposer
