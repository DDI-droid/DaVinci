#pragma once
#define DV_BULK_CALLS(X)                                                                                              \
    X(dv_add_s) X(dv_axpy) X(dv_sub) X(dv_add) X(dv_mul) X(dv_div) X(dv_scale) X(dv_clamp) X(dv_sqrt) X(dv_gather)    \
    X(dv_scatter_add) X(dv_select_lt0) X(dv_select_idx) X(dv_grid_make) X(dv_grid_pairs) X(dv_noop)
