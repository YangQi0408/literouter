#pragma once

// Work around GTK 4.16.x's GskCairoRenderer fallback on gtk_snapshot_transform_matrix().
//
// GTK's gtk_snapshot_transform_matrix() creates a GskTransform via gsk_transform_matrix(),
// which leaves its GskTransformCategory as GSK_TRANSFORM_CATEGORY_UNKNOWN (0) even for pure
// 2D translations (such as ScrollView children_transform) and 2D affine transforms. When
// GskCairoRenderer draws a transform node with category <= GSK_TRANSFORM_CATEGORY_3D (2) —
// e.g. in software environments, VMs, or self-contained Linux bundles without Mesa/EGL — it
// paints solid hotpink (#FF69B4) across the node bounds instead of rendering its subtree.
//
// Decomposing 2D affine matrices into gtk_snapshot_translate / gtk_snapshot_scale /
// gsk_transform_parse("matrix(...)") + gtk_snapshot_transform preserves categories 2D_TRANSLATE
// (5), 2D_AFFINE (4), and 2D (3), eliminating the fallback while forwarding genuine 3D matrices.

#include <cmath>

namespace lrdesktop::gtkfix {

enum class TransformKind {
    Identity,
    Translate2D,
    ScaleTranslate2D,
    Affine2D,
    Fallback3D,
};

struct Matrix2D {
    float xx = 1.0F;
    float yx = 0.0F;
    float xy = 0.0F;
    float yy = 1.0F;
    float x0 = 0.0F;
    float y0 = 0.0F;
};

inline bool isNear(float value, float target, float eps = 1e-6F) {
    return std::fabs(value - target) <= eps;
}

inline TransformKind classifyMatrix2D(const float m[16], Matrix2D &out) {
    if (m == nullptr) {
        return TransformKind::Fallback3D;
    }
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(m[i])) {
            return TransformKind::Fallback3D;
        }
    }
    // Graphene stores 4x4 matrices in column-major order matching
    // graphene_matrix_init_from_2d(m, xx, yx, xy, yy, x0, y0):
    //   col0 = (xx, yx, 0, 0), col1 = (xy, yy, 0, 0),
    //   col2 = (0,  0,  1, 0), col3 = (x0, y0, 0, 1).
    if (!isNear(m[2], 0.0F) || !isNear(m[3], 0.0F) || !isNear(m[6], 0.0F) ||
        !isNear(m[7], 0.0F) || !isNear(m[8], 0.0F) || !isNear(m[9], 0.0F) ||
        !isNear(m[10], 1.0F) || !isNear(m[11], 0.0F) || !isNear(m[14], 0.0F) ||
        !isNear(m[15], 1.0F)) {
        return TransformKind::Fallback3D;
    }

    out = Matrix2D{m[0], m[1], m[4], m[5], m[12], m[13]};

    if (out.xx == 1.0F && out.yx == 0.0F && out.xy == 0.0F && out.yy == 1.0F) {
        if (out.x0 == 0.0F && out.y0 == 0.0F) {
            return TransformKind::Identity;
        }
        return TransformKind::Translate2D;
    }
    if (out.yx == 0.0F && out.xy == 0.0F && out.xx != 0.0F && out.yy != 0.0F) {
        return TransformKind::ScaleTranslate2D;
    }
    return TransformKind::Affine2D;
}

}  // namespace lrdesktop::gtkfix

#if defined(__linux__) && defined(LR_GTK_TRANSFORM_HOOK)

#include <cstdio>
#include <dlfcn.h>

extern "C" {

struct GtkSnapshot;
struct GskTransform;
struct graphene_matrix_t;
struct graphene_point_t {
    float x;
    float y;
};

void graphene_matrix_to_float(const graphene_matrix_t *matrix, float *v);
void gtk_snapshot_translate(GtkSnapshot *snapshot, const graphene_point_t *point);
void gtk_snapshot_scale(GtkSnapshot *snapshot, float factor_x, float factor_y);
void gtk_snapshot_transform(GtkSnapshot *snapshot, GskTransform *transform);
int gsk_transform_parse(const char *string, GskTransform **out_transform);
void gsk_transform_unref(GskTransform *transform);
char *g_ascii_dtostr(char *buffer, int buf_len, double d);

__attribute__((visibility("hidden")))
void gtk_snapshot_transform_matrix(GtkSnapshot *snapshot, const graphene_matrix_t *matrix) {
    using TransformMatrixFn = void (*)(GtkSnapshot *, const graphene_matrix_t *);
    auto callReal = [&](GtkSnapshot *s, const graphene_matrix_t *mat) {
        static TransformMatrixFn real_fn = []() -> TransformMatrixFn {
            void *sym = dlsym(RTLD_NEXT, "gtk_snapshot_transform_matrix");
            auto *fn = reinterpret_cast<TransformMatrixFn>(sym);
            return (fn != &gtk_snapshot_transform_matrix) ? fn : nullptr;
        }();
        if (real_fn != nullptr) {
            real_fn(s, mat);
        }
    };

    if (snapshot == nullptr || matrix == nullptr) {
        callReal(snapshot, matrix);
        return;
    }

    float values[16]{};
    graphene_matrix_to_float(matrix, values);

    lrdesktop::gtkfix::Matrix2D m2d;
    const auto kind = lrdesktop::gtkfix::classifyMatrix2D(values, m2d);
    switch (kind) {
    case lrdesktop::gtkfix::TransformKind::Identity:
        return;
    case lrdesktop::gtkfix::TransformKind::Translate2D: {
        const graphene_point_t point{m2d.x0, m2d.y0};
        gtk_snapshot_translate(snapshot, &point);
        return;
    }
    case lrdesktop::gtkfix::TransformKind::ScaleTranslate2D: {
        if (m2d.x0 != 0.0F || m2d.y0 != 0.0F) {
            const graphene_point_t point{m2d.x0, m2d.y0};
            gtk_snapshot_translate(snapshot, &point);
        }
        gtk_snapshot_scale(snapshot, m2d.xx, m2d.yy);
        return;
    }
    case lrdesktop::gtkfix::TransformKind::Affine2D: {
        // Format numbers with GLib's locale-independent g_ascii_dtostr so non-C
        // LC_NUMERIC locales (decimal comma) cannot break gsk_transform_parse().
        char s_xx[64], s_yx[64], s_xy[64], s_yy[64], s_x0[64], s_y0[64];
        g_ascii_dtostr(s_xx, sizeof(s_xx), static_cast<double>(m2d.xx));
        g_ascii_dtostr(s_yx, sizeof(s_yx), static_cast<double>(m2d.yx));
        g_ascii_dtostr(s_xy, sizeof(s_xy), static_cast<double>(m2d.xy));
        g_ascii_dtostr(s_yy, sizeof(s_yy), static_cast<double>(m2d.yy));
        g_ascii_dtostr(s_x0, sizeof(s_x0), static_cast<double>(m2d.x0));
        g_ascii_dtostr(s_y0, sizeof(s_y0), static_cast<double>(m2d.y0));

        char expr[448];
        std::snprintf(expr, sizeof(expr), "matrix(%s, %s, %s, %s, %s, %s)",
                      s_xx, s_yx, s_xy, s_yy, s_x0, s_y0);

        GskTransform *parsed = nullptr;
        if (gsk_transform_parse(expr, &parsed) != 0 && parsed != nullptr) {
            gtk_snapshot_transform(snapshot, parsed);
            gsk_transform_unref(parsed);
            return;
        }
        if (parsed != nullptr) {
            gsk_transform_unref(parsed);
        }
        break;
    }
    case lrdesktop::gtkfix::TransformKind::Fallback3D:
        break;
    }

    callReal(snapshot, matrix);
}

}  // extern "C"

#endif
