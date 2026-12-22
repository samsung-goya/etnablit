// SPDX-License-Identifier: GPL-2.0-or-later
//
// A sketch of a drm_hwcomposer backend that merges the layers with etnablit and
// gives the display one buffer, or two if one layer is a video that an overlay plane
// can show. Written against drm_hwcomposer af35ba1 (Dec 2026). It has been compiled
// against those headers, but never run on Android.
//
// The planner decides what etnablit can draw and what goes to the overlay. The commit
// sink draws the rest, the UI, just before the normal KMS commit, and passes the GPU's
// fence on to the display. The UI lies above the video and has a hole to see it through.

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <memory>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

#include <drm/drm_fourcc.h>

#include "backend/BackendManager.h"
#include "backend/GenericBackend.h"
#include "bufferinfo/BufferInfoGetter.h"
#include "compositor/ICompositorDisplay.h"
#include "compositor/LayerToPlaneJoiningPlan.h"
#include "drm/DrmAtomicCommitSink.h"
#include "drm/DrmDevice.h"
#include "drm/DrmDisplayPipeline.h"
#include "drm/DrmFbImporter.h"
#include "drm/DrmPlane.h"
#include "etnablit.h"

namespace android::drm_hwcomposer {
namespace {

// A plan entry with a plane is a video for that plane. The others are for etnablit.
using Joining = LayerToPlaneJoiningPlan::LayerToPlaneJoining;

bool HasVideo(const std::vector<Joining> &plan) {
  return std::any_of(plan.begin(), plan.end(), [](const Joining &j) { return !!j.plane; });
}

// The buffers of one display
struct Screen {
  uint32_t width = 0, height = 0;
  // Two are enough: HwcDisplay waits for the last frame to be on the screen before it
  // commits the next one, so by then the other buffer is free.
  std::array<LayerData, 2> images;
  size_t next = 0;
  std::vector<Joining> drawn;  // what the other buffer shows

  bool Resize(const DrmDisplayPipeline &pipe, uint32_t w, uint32_t h) {
    if (w == width && h == height)
      return true;
    width = height = 0;
    drawn.clear();
    for (LayerData &image : images) {
      image = {};
      image.bi = pipe.device->CreateDumbBuffer(w, h, DRM_FORMAT_ARGB8888);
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

// An etnablit frame made from a plan
struct Frame {
  etnablit_buffer target;
  std::vector<etnablit_buffer> buffers;
  std::vector<etnablit_layer> layers;
  bool over_video;

  Frame(const Screen &screen, const std::vector<Joining> &plan)
      : target(ToBuffer(*screen.images[screen.next].bi)), over_video(HasVideo(plan)) {
    if (!over_video)
      target.format = DRM_FORMAT_XRGB8888;  // saves drawing black
    buffers.reserve(plan.size());  // the layers point into it
    for (const Joining &j : plan) {
      if (j.plane) {
        // The hole: replaces what is below the video by transparent pixels
        etnablit_layer hole = ToLayer({}, nullptr, screen);
        if (const auto &r = j.layer.pi.display_frame.i_rect)
          hole.dst = {r->left, r->top, r->right, r->bottom};
        hole.blend = ETNABLIT_BLEND_NONE;
        layers.push_back(hole);
        continue;
      }
      if (j.layer.bi)
        buffers.push_back(ToBuffer(*j.layer.bi));
      layers.push_back(ToLayer(j.layer, j.layer.bi ? &buffers.back() : nullptr, screen));
    }
  }
  etnablit_frame Get() const {
    // The display multiplies by alpha itself, and the UI must be opaque beside the video
    return {&target, 0xff000000, layers.data(), static_cast<uint32_t>(layers.size()), over_video};
  }
};

// Would these two layers look the same in the UI buffer?
bool SameLayer(const Joining &a, const Joining &b) {
  const LayerData &x = a.layer, &y = b.layer;
  if (!a.plane != !b.plane || x.pi.display_frame != y.pi.display_frame)
    return false;
  if (a.plane)
    return true;  // the hole does not depend on the picture

  auto props = [](const PresentInfo &p) {
    return std::tuple(p.alpha, p.transform.hflip, p.transform.vflip, p.transform.rotate90);
  };
  if (!x.bi != !y.bi || props(x.pi) != props(y.pi) || x.pi.source_crop != y.pi.source_crop)
    return false;
  if (!x.bi) {
    const SolidColor c = x.solid_color.value_or(SolidColor{0, 0, 0, 0});
    const SolidColor d = y.solid_color.value_or(SolidColor{0, 0, 0, 0});
    return std::tie(c.r, c.g, c.b, c.a) == std::tie(d.r, d.g, d.b, d.a);
  }
  if (!y.bi->fds_shared || x.bi->fds_shared != y.bi->fds_shared ||
      x.acquire_fence != y.acquire_fence ||
      x.bi->blend_mode != y.bi->blend_mode || x.bi->color_encoding != y.bi->color_encoding ||
      x.bi->sample_range != y.bi->sample_range)
    return false;
  // The same buffer may hold a new picture. That comes with a new fence or, if there is
  // none, with damage. SurfaceFlinger uses an empty rectangle for "no damage".
  const auto &damage = y.pi.damage.dmg_rects;
  return y.acquire_fence ||
         (!damage.empty() && std::all_of(damage.begin(), damage.end(), [](const IRect &r) {
            return r.Width() == 0 || r.Height() == 0;
          }));
}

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

    // Try the overlay first. The driver knows its limits, such as the scale, so ask it.
    const auto [video, overlay] = FindVideo(layers);
    if (overlay) {
      auto result = Plan(display, layers, screen, video, overlay);
      if (result && display->TestComposition(*result).success)
        return {std::move(*result)};
    }
    if (auto result = Plan(display, layers, screen, 0, nullptr))
      return {std::move(*result)};
    return {GetFlattenedComposition(layers, FlattenReason::kNone)};
  }

 private:
  using Overlay = std::shared_ptr<BindingOwner<DrmPlane>>;

  // The topmost video that a plane may be able to show, and the plane
  std::pair<size_t, Overlay> FindVideo(const std::vector<const HwcLayer *> &layers) const {
    const auto planes = pipe_->GetUsablePlanes().first;
    for (size_t i = layers.size(); i-- > 0;) {
      const LayerData &d = layers[i]->GetLayerData();
      if (layers[i]->GetSfType() != CompositionType::kDevice || !Supported(*layers[i]) || !d.fb ||
          BufferInfoGetter::IsDrmFormatRgb(d.bi->format) ||
          d.bi->sample_range == BufferSampleRange::kFullRange ||
          d.bi->color_encoding == BufferColorEncoding::kItuRec2020)
        continue;
      for (const Overlay &plane : planes)
        if (plane != pipe_->primary_plane && plane->Get()->IsValidForLayer(&d))
          return {i, plane};
    }
    return {0, nullptr};
  }

  // overlay: the plane for layers[video], or null to draw all layers. Returns nothing if
  // SurfaceFlinger would have to draw everything, or the video.
  std::optional<ValidatedComposition> Plan(const ICompositorDisplay *display,
                                           const std::vector<const HwcLayer *> &layers,
                                           const Screen &screen, size_t video,
                                           const Overlay &overlay) const {
    std::vector<Joining> all;
    for (size_t i = 0; i < layers.size(); i++) {
      LayerData d = layers[i]->GetLayerData();
      const bool is_video = overlay && i == video;
      // The plane would keep the last video's matrix
      if (is_video && d.bi->color_encoding == BufferColorEncoding::kUndefined)
        d.bi->color_encoding = BufferColorEncoding::kItuRec601;
      all.emplace_back(std::move(d), is_video ? overlay : nullptr, static_cast<int>(i));
    }
    const Frame frame(screen, all);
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
    if ((first == 0 && last == layers.size() - 1) || (overlay && first <= video && video <= last))
      return {};

    ValidatedComposition result;
    auto plan = std::make_shared<LayerToPlaneJoiningPlan>();
    auto add = [&](LayerData d, const Overlay &plane) {
      const int z = static_cast<int>(plan->plan.size());
      plan->plan.emplace_back(std::move(d), plane, z);
    };
    for (size_t i = 0; i < layers.size(); i++) {
      if (i >= first && i <= last) {
        result.composition_types[layers[i]] = CompositionType::kClient;
        if (i == first) {
          // HwcDisplay puts the real client buffer in this entry before the commit
          plan->client_z_order = static_cast<int>(plan->plan.size());
          add(display->GetClientLayer().GetLayerData(), nullptr);
        }
        continue;
      }
      result.composition_types[layers[i]] =
          layers[i]->GetSfType() == CompositionType::kSolidColor ? CompositionType::kSolidColor
                                                                 : CompositionType::kDevice;
      add(std::move(all[i].layer), all[i].plane);
    }
    result.composition_plan = std::move(plan);
    return result;
  }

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
      if (IsOurs(arg) && !Merge(manager, arg, nullptr))
        return CommitStatus::InternalFailure();
    return DrmAtomicCommitSink::TestAtomicCommit(merged);
  }

  CommitStatusOr<Results> ExecuteAtomicCommit(const Args &args) const override {
    Args merged = args;
    std::vector<std::pair<Screen *, std::vector<Joining>>> drawn;
    for (auto &[manager, arg] : merged) {
      if (!IsOurs(arg))
        continue;
      std::vector<Joining> ui;
      if (!Merge(manager, arg, &ui))
        return CommitStatusOr<Results>(CommitStatus::InternalFailure());
      if (!ui.empty())
        drawn.emplace_back(&compositor_->screens[manager], std::move(ui));
    }
    auto result = DrmAtomicCommitSink::ExecuteAtomicCommit(merged);
    for (auto &[screen, ui] : drawn) {
      if (!result.IsSuccess())
        continue;
      screen->next ^= 1;
      screen->drawn = std::move(ui);
    }
    return result;
  }

 private:
  // A frame that is only a video needs no drawing and goes to the display as it is
  static bool IsOurs(const AtomicCommitArgs &arg) {
    return arg.composition &&
           std::any_of(arg.composition->plan.begin(), arg.composition->plan.end(),
                       [](const Joining &j) { return !j.plane; });
  }

  // Replaces the layers for etnablit by one buffer. drawn: null to draw nothing. Else it
  // receives what was drawn, or stays empty if the last buffer can be shown again.
  bool Merge(const AtomicStateManager *manager, AtomicCommitArgs &arg,
             std::vector<Joining> *drawn) const {
    const auto it = compositor_->screens.find(manager);
    const auto plane = planes_->find(manager);
    if (it == compositor_->screens.end() || plane == planes_->end())
      return false;
    const Screen &screen = it->second;
    const std::vector<Joining> &layers = arg.composition->plan;
    LayerData image = screen.images[screen.next];
    auto primary = plane->second.lock();
    if (!image.bi || !primary)
      return false;

    if (drawn != nullptr) {
      if (std::equal(screen.drawn.begin(), screen.drawn.end(), layers.begin(), layers.end(),
                     SameLayer)) {
        image = screen.images[screen.next ^ 1];  // only the video changed, or nothing
      } else {
        const Frame frame(screen, layers);
        const etnablit_frame f = frame.Get();
        int done = -1;
        if (etnablit_compose(compositor_->eb, &f, &done) != 0)
          return false;
        image.acquire_fence = MakeSharedFd(done);  // the display waits for the GPU
        *drawn = layers;
        for (Joining &j : *drawn) {
          if (!j.plane)
            continue;
          LayerData hole;  // do not hold on to the video frame
          hole.pi.display_frame = j.layer.pi.display_frame;
          j.layer = std::move(hole);
        }
      }
    }

    auto plan = std::make_shared<LayerToPlaneJoiningPlan>();
    for (const Joining &j : layers)
      if (j.plane)
        plan->plan.emplace_back(LayerData(j.layer), j.plane, 0);
    const int z = static_cast<int>(plan->plan.size());
    image.bi->blend_mode = z > 0 ? BufferBlendMode::kCoverage : BufferBlendMode::kNone;
    plan->plan.emplace_back(std::move(image), std::move(primary), z);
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
