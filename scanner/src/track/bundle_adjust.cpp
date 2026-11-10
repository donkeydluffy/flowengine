// Bundle adjustment and fragment corrections (flowengine_scanner/bundle_adjust.h).
#include "flowengine_scanner/bundle_adjust.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <unordered_map>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/fragments.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/recon.h"
#include "flowengine_scanner/tracking.h"

namespace fe::scanner {
namespace {

using Vec6 = std::array<double, 6>;
// Row-major 6x6 and 6x3 blocks.
using Mat6 = std::array<double, 36>;
using Mat63 = std::array<double, 18>;

constexpr double kMinDiagonal = 1e-6;
constexpr double kMaxDiagonal = 1e32;
constexpr double kMaxLambda = 1e16;
constexpr double kStepTolerance = 1e-12;

// 2x3 Jacobian rows.
struct Jac23 {
  std::array<Vec3, 2> row;
};

// Pixel of the camera-frame point `x` and d(pixel)/d(x); false when x is behind the camera.
bool project_with_jacobian(const CameraIntrinsics& k, Vec3 x, Vec2& pixel, Jac23& jacobian) {
  if (!(x.z > 0)) {
    return false;
  }
  const double iz = 1.0 / x.z;
  // The pixel exactly as project() computes it, so that the cost of linearize() and of
  // evaluate() agree bit for bit (the step acceptance compares them).
  const Vec2 n{x.x / x.z, x.y / x.z};
  std::array<double, 4> jd{};
  distort(k.distortion, n, jd);
  pixel = normalized_to_pixel(k, n);
  // d(n)/d(x) = [[1/z, 0, -x/z^2], [0, 1/z, -y/z^2]].
  const Vec3 dnx{iz, 0, -n.x * iz};
  const Vec3 dny{0, iz, -n.y * iz};
  jacobian.row[0] = ((dnx * jd[0]) + (dny * jd[1])) * k.fx;
  jacobian.row[1] = ((dnx * jd[2]) + (dny * jd[3])) * k.fy;
  return true;
}

// a (2x3) * m (3x3).
Jac23 times(const Jac23& a, const Mat3& m) {
  Jac23 r;
  for (std::size_t i = 0; i < 2; ++i) {
    r.row[i] = transpose(m) * a.row[i];
  }
  return r;
}

// Huber loss of a residual of length s, and its IRLS weight.
double huber_loss(double s, double delta) noexcept {
  return s <= delta ? s * s : (2.0 * delta * s) - (delta * delta);
}
double huber_weight(double s, double delta) noexcept {
  return s <= delta ? 1.0 : delta / s;
}

// Lower Cholesky factor of a symmetric 6x6 matrix; false when not positive definite.
bool cholesky6(const Mat6& a, Mat6& l) {
  l = Mat6{};
  for (std::size_t j = 0; j < 6; ++j) {
    double d = a[(j * 6) + j];
    for (std::size_t k = 0; k < j; ++k) {
      d -= l[(j * 6) + k] * l[(j * 6) + k];
    }
    if (!(d > 0)) {
      return false;
    }
    l[(j * 6) + j] = std::sqrt(d);
    for (std::size_t i = j + 1; i < 6; ++i) {
      double s = a[(i * 6) + j];
      for (std::size_t k = 0; k < j; ++k) {
        s -= l[(i * 6) + k] * l[(j * 6) + k];
      }
      l[(i * 6) + j] = s / l[(j * 6) + j];
    }
  }
  return true;
}

// Inverse of a symmetric positive definite 6x6 matrix (L^-T L^-1, column by column); false
// when not positive definite.
bool invert6(const Mat6& a, Mat6& inverse) {
  Mat6 l;
  if (!cholesky6(a, l)) {
    return false;
  }
  for (std::size_t c = 0; c < 6; ++c) {
    Vec6 y{};
    for (std::size_t i = 0; i < 6; ++i) {
      double s = i == c ? 1.0 : 0.0;
      for (std::size_t k = 0; k < i; ++k) {
        s -= l[(i * 6) + k] * y[k];
      }
      y[i] = s / l[(i * 6) + i];
    }
    for (std::size_t ii = 6; ii-- > 0;) {
      double s = y[ii];
      for (std::size_t k = ii + 1; k < 6; ++k) {
        s -= l[(k * 6) + ii] * inverse[(k * 6) + c];
      }
      inverse[(ii * 6) + c] = s / l[(ii * 6) + ii];
    }
  }
  return true;
}

Vec6 mul6(const Mat6& a, const Vec6& x) {
  Vec6 r{};
  for (std::size_t i = 0; i < 6; ++i) {
    double s = 0;
    for (std::size_t k = 0; k < 6; ++k) {
      s += a[(i * 6) + k] * x[k];
    }
    r[i] = s;
  }
  return r;
}

// b (6x3) * x.
Vec6 mul63(const Mat63& b, Vec3 x) {
  Vec6 r{};
  for (std::size_t i = 0; i < 6; ++i) {
    r[i] = (b[i * 3] * x.x) + (b[(i * 3) + 1] * x.y) + (b[(i * 3) + 2] * x.z);
  }
  return r;
}

// b^T (3x6) * y.
Vec3 mul36(const Mat63& b, const Vec6& y) {
  Vec3 r;
  for (std::size_t i = 0; i < 6; ++i) {
    r.x += b[i * 3] * y[i];
    r.y += b[(i * 3) + 1] * y[i];
    r.z += b[(i * 3) + 2] * y[i];
  }
  return r;
}

void add6(Vec6& a, const Vec6& b) {
  for (std::size_t i = 0; i < 6; ++i) {
    a[i] += b[i];
  }
}

double clamp_diagonal(double d) {
  return std::min(std::max(d, kMinDiagonal), kMaxDiagonal);
}

// The normal equations at the current values.
struct Normal {
  std::vector<Mat6> hpp;
  std::vector<Vec6> gp;
  std::vector<Mat3> hmm;
  std::vector<Vec3> gm;
  // H_pm per observation (zero for the fixed pose).
  std::vector<Mat63> hpm;
  double cost = 0;
};

// One camera's linearized residual of an observation: residual, IRLS weight, Jacobians with
// respect to the pose (rotation, then translation) and to the point.
struct Linearized {
  std::array<double, 2> residual{};
  double weight = 0;
  double loss = 0;
  std::array<Vec6, 2> pose{};
  Jac23 point;
};

class Solver {
 public:
  Solver(const StereoCalibration& cal, BaProblem& problem, const BaOptions& options,
         const BaCancel& cancel)
      : cal_(&cal), p_(&problem), o_(&options), cancel_(&cancel) {}

  Result<BaSummary> run() {
    BaSummary s;
    double sq = 0;
    std::size_t n = 0;
    double cost = 0;
    if (!evaluate(p_->poses, p_->points, cost, &sq, &n)) {
      return invalid_argument_error("bundle_adjust: an observation is behind a camera");
    }
    s.cost_before = cost;
    s.rms_before_px = n > 0 ? std::sqrt(sq / static_cast<double>(n)) : 0;
    if (p_->observations.empty() || p_->poses.empty()) {
      s.cost_after = cost;
      s.rms_after_px = s.rms_before_px;
      s.converged = true;
      return s;
    }
    FE_RETURN_IF_ERROR(solve(s));
    double after = 0;
    evaluate(p_->poses, p_->points, after, &sq, &n);
    s.cost_after = after;
    s.rms_after_px = n > 0 ? std::sqrt(sq / static_cast<double>(n)) : 0;
    return s;
  }

 private:
  bool cancelled() const { return *cancel_ && (*cancel_)(); }

  // The Huber cost of `poses` / `points`; false when an observation is behind a camera.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): sum of squares, then the count.
  bool evaluate(const std::vector<RigidTransform>& poses, const std::vector<Vec3>& points,
                double& cost, double* squares, std::size_t* count) const {
    double c = 0;
    double sq = 0;
    for (const BaObservation& ob : p_->observations) {
      const std::optional<StereoPixel> pixel =
          project_stereo(*cal_, poses[ob.pose], points[ob.point]);
      if (!pixel) {
        return false;
      }
      for (const Vec2 e : {pixel->left - ob.left, pixel->right - ob.right}) {
        const double s2 = dot(e, e);
        sq += s2;
        c += 0.5 * huber_loss(std::sqrt(s2), o_->huber_px);
      }
    }
    cost = c;
    if (squares != nullptr) {
      *squares = sq;
      *count = 2 * p_->observations.size();
    }
    return true;
  }

  // Camera `cam` of observation `ob` at camera-frame point `xc`; false when behind the camera.
  bool linearize_camera(const BaObservation& ob, const Mat3& rt, Vec3 xc, std::size_t cam,
                        Linearized& out) const {
    const bool left = cam == 0;
    Vec2 pixel;
    Jac23 jp;
    if (!project_with_jacobian(left ? cal_->left : cal_->right,
                               left ? xc : cal_->right_from_left.apply(xc), pixel, jp)) {
      return false;
    }
    const Jac23 a = left ? jp : times(jp, cal_->right_from_left.rotation);
    const Vec2 e = pixel - (left ? ob.left : ob.right);
    const double s = norm(e);
    out.residual = {e.x, e.y};
    out.weight = huber_weight(s, o_->huber_px);
    out.loss = 0.5 * huber_loss(s, o_->huber_px);
    // d(x_c) / d(theta) = skew(x_c), d(x_c) / d(t) = -R^T, d(x_c) / d(point) = R^T.
    out.point = times(a, rt);
    const Jac23 jtheta = times(a, Mat3::skew(xc));
    for (std::size_t r = 0; r < 2; ++r) {
      for (std::size_t k = 0; k < 3; ++k) {
        out.pose[r][k] = jtheta.row[r][k];
        out.pose[r][k + 3] = -out.point.row[r][k];
      }
    }
    return true;
  }

  // Adds one camera's terms to the normal equations.
  static void accumulate(const Linearized& l, const BaObservation& ob, std::size_t oi, Normal& ne) {
    Mat3& hmm = ne.hmm[ob.point];
    for (std::size_t r = 0; r < 2; ++r) {
      hmm = hmm + (Mat3::outer(l.point.row[r], l.point.row[r]) * l.weight);
      ne.gm[ob.point] += l.point.row[r] * (l.weight * l.residual[r]);
    }
    if (ob.pose == 0) {
      return;
    }
    Mat6& hpp = ne.hpp[ob.pose];
    Vec6& gp = ne.gp[ob.pose];
    Mat63& hpm = ne.hpm[oi];
    for (std::size_t r = 0; r < 2; ++r) {
      for (std::size_t i = 0; i < 6; ++i) {
        const double wi = l.weight * l.pose[r][i];
        gp[i] += wi * l.residual[r];
        for (std::size_t k = 0; k < 6; ++k) {
          hpp[(i * 6) + k] += wi * l.pose[r][k];
        }
        for (std::size_t k = 0; k < 3; ++k) {
          hpm[(i * 3) + k] += wi * l.point.row[r][k];
        }
      }
    }
  }

  void linearize(Normal& ne) const {
    const std::size_t poses = p_->poses.size();
    ne.hpp.assign(poses, Mat6{});
    ne.gp.assign(poses, Vec6{});
    ne.hmm.assign(p_->points.size(), Mat3{});
    ne.gm.assign(p_->points.size(), Vec3{});
    ne.hpm.assign(p_->observations.size(), Mat63{});
    ne.cost = 0;
    for (std::size_t oi = 0; oi < p_->observations.size(); ++oi) {
      const BaObservation& ob = p_->observations[oi];
      const RigidTransform& pose = p_->poses[ob.pose];
      const Mat3 rt = transpose(pose.rotation);
      const Vec3 xc = rt * (p_->points[ob.point] - pose.translation);
      for (std::size_t cam = 0; cam < 2; ++cam) {
        Linearized l;
        // evaluate() rejected values that put an observation behind a camera.
        if (linearize_camera(ob, rt, xc, cam, l)) {
          ne.cost += l.loss;
          accumulate(l, ob, oi, ne);
        }
      }
    }
  }

  // S x = H_mm x - H_mp H_pp^-1 H_pm x (damped blocks).
  void schur_product(const std::vector<Vec3>& x, std::vector<Vec3>& out) {
    std::fill(y_.begin(), y_.end(), Vec6{});
    for (std::size_t oi = 0; oi < p_->observations.size(); ++oi) {
      const BaObservation& ob = p_->observations[oi];
      if (ob.pose != 0) {
        add6(y_[ob.pose], mul63(ne_.hpm[oi], x[ob.point]));
      }
    }
    for (std::size_t k = 1; k < p_->poses.size(); ++k) {
      y_[k] = mul6(hinv_[k], y_[k]);
    }
    for (std::size_t m = 0; m < x.size(); ++m) {
      out[m] = hmm_[m] * x[m];
    }
    for (std::size_t oi = 0; oi < p_->observations.size(); ++oi) {
      const BaObservation& ob = p_->observations[oi];
      if (ob.pose != 0) {
        out[ob.point] -= mul36(ne_.hpm[oi], y_[ob.pose]);
      }
    }
  }

  // Preconditioned conjugate gradients on S dm = b; Cancelled when asked to stop.
  Status pcg(const std::vector<Vec3>& b, std::vector<Vec3>& x, BaSummary& s) {
    const std::size_t n = b.size();
    x.assign(n, Vec3{});
    std::vector<Vec3> r = b;
    std::vector<Vec3> z(n);
    std::vector<Vec3> d(n);
    std::vector<Vec3> q(n);
    double bb = 0;
    double rz = 0;
    for (std::size_t i = 0; i < n; ++i) {
      bb += dot(b[i], b[i]);
      z[i] = precond_[i] * r[i];
      d[i] = z[i];
      rz += dot(r[i], z[i]);
    }
    const double stop = o_->pcg_tolerance * o_->pcg_tolerance * bb;
    for (std::size_t it = 0; it < o_->max_pcg_iterations && bb > 0; ++it) {
      if (cancelled()) {
        return {StatusCode::Cancelled, "bundle_adjust: cancelled"};
      }
      ++s.pcg_iterations;
      schur_product(d, q);
      double dq = 0;
      for (std::size_t i = 0; i < n; ++i) {
        dq += dot(d[i], q[i]);
      }
      if (!(dq > 0)) {
        break;
      }
      const double alpha = rz / dq;
      double rr = 0;
      for (std::size_t i = 0; i < n; ++i) {
        x[i] += d[i] * alpha;
        r[i] -= q[i] * alpha;
        rr += dot(r[i], r[i]);
      }
      if (rr <= stop) {
        break;
      }
      double rz_next = 0;
      for (std::size_t i = 0; i < n; ++i) {
        z[i] = precond_[i] * r[i];
        rz_next += dot(r[i], z[i]);
      }
      const double beta = rz_next / rz;
      rz = rz_next;
      for (std::size_t i = 0; i < n; ++i) {
        d[i] = z[i] + (d[i] * beta);
      }
    }
    return {};
  }

  // The block-Jacobi preconditioner: the inverses of S's diagonal blocks, H_mm minus, over the
  // observations, B^T H_pp^-1 B.
  void build_preconditioner() {
    std::vector<Mat3> diag = hmm_;
    for (std::size_t oi = 0; oi < p_->observations.size(); ++oi) {
      const BaObservation& ob = p_->observations[oi];
      if (ob.pose == 0) {
        continue;
      }
      const Mat63& b = ne_.hpm[oi];
      for (std::size_t c = 0; c < 3; ++c) {
        Vec3 unit;
        unit[c] = 1.0;
        const Vec3 col = mul36(b, mul6(hinv_[ob.pose], mul63(b, unit)));
        for (std::size_t i = 0; i < 3; ++i) {
          diag[ob.point](i, c) -= col[i];
        }
      }
    }
    precond_.resize(p_->points.size());
    for (std::size_t m = 0; m < p_->points.size(); ++m) {
      if (!invert(diag[m], precond_[m], 0)) {
        precond_[m] = Mat3::identity();
      }
    }
  }

  // Damps the blocks with `lambda`, inverts the pose blocks and builds the preconditioner;
  // false when a pose block is not positive definite.
  bool prepare_step(double lambda) {
    const std::size_t poses = p_->poses.size();
    hinv_.assign(poses, Mat6{});
    for (std::size_t k = 1; k < poses; ++k) {
      Mat6 h = ne_.hpp[k];
      for (std::size_t i = 0; i < 6; ++i) {
        h[(i * 6) + i] += lambda * clamp_diagonal(ne_.hpp[k][(i * 6) + i]);
      }
      if (!invert6(h, hinv_[k])) {
        return false;
      }
    }
    hmm_.resize(p_->points.size());
    for (std::size_t m = 0; m < p_->points.size(); ++m) {
      hmm_[m] = ne_.hmm[m];
      for (std::size_t i = 0; i < 3; ++i) {
        hmm_[m](i, i) += lambda * clamp_diagonal(ne_.hmm[m](i, i));
      }
    }
    build_preconditioner();
    y_.assign(poses, Vec6{});
    return true;
  }

  // One damped step: dp (per pose) and dm (per point). Cancelled when asked to stop.
  Status step(std::vector<Vec6>& dp, std::vector<Vec3>& dm, BaSummary& s) {
    const std::size_t poses = p_->poses.size();
    // b = -g_m + H_mp H_pp^-1 g_p.
    std::vector<Vec6> hg(poses, Vec6{});
    for (std::size_t k = 1; k < poses; ++k) {
      hg[k] = mul6(hinv_[k], ne_.gp[k]);
    }
    std::vector<Vec3> b(p_->points.size());
    for (std::size_t m = 0; m < b.size(); ++m) {
      b[m] = -ne_.gm[m];
    }
    for (std::size_t oi = 0; oi < p_->observations.size(); ++oi) {
      const BaObservation& ob = p_->observations[oi];
      if (ob.pose != 0) {
        b[ob.point] += mul36(ne_.hpm[oi], hg[ob.pose]);
      }
    }
    FE_RETURN_IF_ERROR(pcg(b, dm, s));
    // dp = H_pp^-1 (-g_p - H_pm dm).
    std::vector<Vec6> rhs(poses, Vec6{});
    for (std::size_t k = 1; k < poses; ++k) {
      for (std::size_t i = 0; i < 6; ++i) {
        rhs[k][i] = -ne_.gp[k][i];
      }
    }
    for (std::size_t oi = 0; oi < p_->observations.size(); ++oi) {
      const BaObservation& ob = p_->observations[oi];
      if (ob.pose != 0) {
        const Vec6 v = mul63(ne_.hpm[oi], dm[ob.point]);
        for (std::size_t i = 0; i < 6; ++i) {
          rhs[ob.pose][i] -= v[i];
        }
      }
    }
    dp.assign(poses, Vec6{});
    for (std::size_t k = 1; k < poses; ++k) {
      dp[k] = mul6(hinv_[k], rhs[k]);
    }
    return {};
  }

  // The model's predicted cost reduction of the step: (lambda d^T D d - g^T d) / 2.
  double predicted(const std::vector<Vec6>& dp, const std::vector<Vec3>& dm, double lambda) const {
    double sum = 0;
    for (std::size_t k = 1; k < dp.size(); ++k) {
      for (std::size_t i = 0; i < 6; ++i) {
        sum += (lambda * clamp_diagonal(ne_.hpp[k][(i * 6) + i]) * dp[k][i] * dp[k][i]) -
               (ne_.gp[k][i] * dp[k][i]);
      }
    }
    for (std::size_t m = 0; m < dm.size(); ++m) {
      for (std::size_t i = 0; i < 3; ++i) {
        sum += (lambda * clamp_diagonal(ne_.hmm[m](i, i)) * dm[m][i] * dm[m][i]) -
               (ne_.gm[m][i] * dm[m][i]);
      }
    }
    return 0.5 * sum;
  }

  // The current values moved by the step into poses_ / points_; true when the step is
  // negligible against the values.
  bool apply_step(const std::vector<Vec6>& dp, const std::vector<Vec3>& dm) {
    poses_ = p_->poses;
    points_ = p_->points;
    double step2 = 0;
    double value2 = 0;
    for (std::size_t k = 1; k < poses_.size(); ++k) {
      const Vec3 dtheta{dp[k][0], dp[k][1], dp[k][2]};
      const Vec3 dt{dp[k][3], dp[k][4], dp[k][5]};
      poses_[k].rotation = poses_[k].rotation * so3_exp(dtheta);
      poses_[k].translation += dt;
      step2 += dot(dtheta, dtheta) + dot(dt, dt);
      value2 += dot(poses_[k].translation, poses_[k].translation);
    }
    for (std::size_t m = 0; m < points_.size(); ++m) {
      points_[m] += dm[m];
      step2 += dot(dm[m], dm[m]);
      value2 += dot(points_[m], points_[m]);
    }
    return std::sqrt(step2) <= kStepTolerance * (std::sqrt(value2) + kStepTolerance);
  }

  Status solve(BaSummary& s) {
    linearize(ne_);
    double lambda = o_->initial_lambda;
    double nu = 2;
    std::vector<Vec6> dp;
    std::vector<Vec3> dm;
    while (s.iterations < o_->max_iterations && lambda <= kMaxLambda) {
      if (cancelled()) {
        return {StatusCode::Cancelled, "bundle_adjust: cancelled"};
      }
      ++s.iterations;
      if (!prepare_step(lambda)) {
        lambda *= nu;
        nu *= 2;
        continue;
      }
      FE_RETURN_IF_ERROR(step(dp, dm, s));
      if (apply_step(dp, dm)) {
        s.converged = true;
        break;
      }
      double cost = 0;
      if (!evaluate(poses_, points_, cost, nullptr, nullptr) || !(cost < ne_.cost)) {
        lambda *= nu;
        nu *= 2;
        continue;
      }
      // Accepted: Nielsen's update of the damping from the gain ratio.
      const double gain = predicted(dp, dm, lambda);
      const double reduction = ne_.cost - cost;
      const double rho = gain > 0 ? reduction / gain : 1.0;
      const double previous = ne_.cost;
      p_->poses.swap(poses_);
      p_->points.swap(points_);
      ++s.accepted;
      linearize(ne_);
      const double t = (2.0 * rho) - 1.0;
      lambda *= std::max(1.0 / 3.0, 1.0 - (t * t * t));
      nu = 2;
      if (reduction <= o_->function_tolerance * previous) {
        s.converged = true;
        break;
      }
    }
    return {};
  }

  const StereoCalibration* cal_;
  BaProblem* p_;
  const BaOptions* o_;
  const BaCancel* cancel_;
  Normal ne_;
  std::vector<Mat6> hinv_;
  std::vector<Mat3> hmm_;
  std::vector<Mat3> precond_;
  std::vector<Vec6> y_;
  std::vector<RigidTransform> poses_;
  std::vector<Vec3> points_;
};

}  // namespace

Status validate_ba_options(const BaOptions& o) {
  if (!(o.huber_px > 0) || !std::isfinite(o.huber_px) || !(o.initial_lambda > 0) ||
      !std::isfinite(o.initial_lambda) || !(o.function_tolerance >= 0) ||
      o.max_pcg_iterations == 0 || !(o.pcg_tolerance > 0) || !std::isfinite(o.pcg_tolerance)) {
    return invalid_argument_error("bundle adjustment option out of range");
  }
  return {};
}

std::optional<StereoPixel> project_stereo(const StereoCalibration& calibration,
                                          const RigidTransform& world_from_camera,
                                          Vec3 p) noexcept {
  const Vec3 xl = transpose(world_from_camera.rotation) * (p - world_from_camera.translation);
  const std::optional<Vec2> l = project(calibration.left, xl);
  const std::optional<Vec2> r = project(calibration.right, calibration.right_from_left.apply(xl));
  if (!l || !r) {
    return std::nullopt;
  }
  return StereoPixel{*l, *r};
}

StereoPixel marker_image_centers(const StereoCalibration& calibration, const Marker3D& marker) {
  const std::optional<std::array<Vec2, 2>> disc =
      marker_disc_centers(calibration, marker.left, marker.right);
  if (!disc) {
    return {marker.left.center, marker.right.center};
  }
  return {normalized_to_pixel(calibration.left, (*disc)[0]),
          normalized_to_pixel(calibration.right, (*disc)[1])};
}

Result<BaSummary> bundle_adjust(const StereoCalibration& calibration, BaProblem& problem,
                                const BaOptions& options, const BaCancel& cancel) {
  FE_RETURN_IF_ERROR(validate_ba_options(options));
  for (const BaObservation& ob : problem.observations) {
    if (ob.pose >= problem.poses.size() || ob.point >= problem.points.size()) {
      return invalid_argument_error("bundle_adjust: observation index out of range");
    }
  }
  return Solver(calibration, problem, options, cancel).run();
}

Result<BaInput> build_ba_input(const StereoCalibration& calibration, const MarkerMapExport& map,
                               const MarkerObsExport& obs, std::size_t min_markers) {
  std::unordered_map<std::uint32_t, std::uint32_t> by_id;
  by_id.reserve(map.markers.size());
  for (std::size_t i = 0; i < map.markers.size(); ++i) {
    by_id.emplace(map.markers[i].id, static_cast<std::uint32_t>(i));
  }
  BaInput in;
  std::vector<std::int64_t> point_of(map.markers.size(), -1);
  struct Pending {
    std::uint32_t map_index;
    StereoPixel observed;
    Vec3 camera;
  };
  std::vector<Pending> kept;
  for (std::size_t ki = 0; ki < obs.keyframes.size(); ++ki) {
    const Keyframe& k = obs.keyframes[ki];
    kept.clear();
    for (const MarkerObservation& o : k.observations) {
      const auto found = by_id.find(o.marker_id);
      if (found == by_id.end() ||
          !project_stereo(calibration, k.world_from_camera, map.markers[found->second].position)) {
        ++in.observations_skipped;
        continue;
      }
      kept.push_back({found->second, marker_image_centers(calibration, o.marker), o.marker.center});
    }
    if (kept.size() < min_markers) {
      ++in.keyframes_skipped;
      in.observations_skipped += kept.size();
      continue;
    }
    const auto pose = static_cast<std::uint32_t>(in.problem.poses.size());
    in.problem.poses.push_back(k.world_from_camera);
    in.keyframe_index.push_back(static_cast<std::uint32_t>(ki));
    for (const Pending& p : kept) {
      if (point_of[p.map_index] < 0) {
        point_of[p.map_index] = static_cast<std::int64_t>(in.problem.points.size());
        in.problem.points.push_back(map.markers[p.map_index].position);
        in.map_index.push_back(p.map_index);
      }
      in.problem.observations.push_back({pose, static_cast<std::uint32_t>(point_of[p.map_index]),
                                         p.observed.left, p.observed.right});
      in.observed_camera.push_back(p.camera);
    }
  }
  if (calibration.left.fx == 0 && !in.problem.observations.empty()) {
    return invalid_argument_error("bundle_adjust: calibration without focal length");
  }
  return in;
}

double ba_consistency_mm(const BaInput& input) {
  const BaProblem& p = input.problem;
  double sum = 0;
  for (std::size_t i = 0; i < p.observations.size(); ++i) {
    const BaObservation& ob = p.observations[i];
    const Vec3 e = p.poses[ob.pose].apply(input.observed_camera[i]) - p.points[ob.point];
    sum += dot(e, e);
  }
  return p.observations.empty() ? 0 : std::sqrt(sum / static_cast<double>(p.observations.size()));
}

MarkerMapExport adjusted_map(const MarkerMapExport& map, const BaInput& input) {
  MarkerMapExport out = map;
  for (std::size_t i = 0; i < input.map_index.size(); ++i) {
    out.markers[input.map_index[i]].position = input.problem.points[i];
  }
  return out;
}

MarkerObsExport adjusted_keyframes(const MarkerObsExport& obs, const BaInput& input) {
  MarkerObsExport out = obs;
  for (std::size_t i = 0; i < input.keyframe_index.size(); ++i) {
    out.keyframes[input.keyframe_index[i]].world_from_camera = input.problem.poses[i];
  }
  return out;
}

FragmentFit fit_fragment_correction(const std::vector<FragmentMarker>& markers,
                                    const std::function<const Vec3*(std::uint32_t)>& adjusted,
                                    double min_spread_mm) {
  FragmentFit fit;
  std::vector<Vec3> source;
  std::vector<Vec3> target;
  std::vector<double> weights;
  double total = 0;
  Vec3 mean;
  for (const FragmentMarker& m : markers) {
    const Vec3* p = adjusted ? adjusted(m.id) : nullptr;
    if (p != nullptr) {
      source.push_back(m.position);
      target.push_back(*p);
      weights.push_back(std::max<double>(1.0, m.observations));
      total += weights.back();
      mean += m.position * weights.back();
    }
  }
  fit.markers = source.size();
  if (source.size() >= 3) {
    // Spread across the best line: the second eigenvalue of the weighted covariance.
    mean = mean / total;
    Mat3 cov;
    for (std::size_t i = 0; i < source.size(); ++i) {
      cov = cov + (Mat3::outer(source[i] - mean, source[i] - mean) * (weights[i] / total));
    }
    const Result<RigidTransform> t =
        std::sqrt(std::max(0.0, symmetric_eigen(cov).values.y)) >= min_spread_mm
            ? kabsch(source, target, weights)
            : Result<RigidTransform>(failed_precondition_error("near-collinear markers"));
    if (t.ok()) {
      fit.corrected_from_world = *t;
      fit.fitted = true;
    }
  }
  double sum = 0;
  for (std::size_t i = 0; i < source.size(); ++i) {
    const double d = norm(fit.corrected_from_world.apply(source[i]) - target[i]);
    sum += d * d;
    fit.max_mm = std::max(fit.max_mm, d);
  }
  fit.rms_mm = source.empty() ? 0 : std::sqrt(sum / static_cast<double>(source.size()));
  for (const FragmentMarker& m : markers) {
    fit.max_shift_mm =
        std::max(fit.max_shift_mm, norm(fit.corrected_from_world.apply(m.position) - m.position));
  }
  return fit;
}

}  // namespace fe::scanner
