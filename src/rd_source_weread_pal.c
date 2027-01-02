#include "weread_app/rd_source_weread.h"

ikb_err_t rd_source_weread_create(rd_source_weread_t **out_src,
                                  const rd_source_weread_cfg_t *cfg,
                                  rd_source_t *out_rd_source) {
    return rd_source_weread_create_via_pal(out_src, cfg, out_rd_source);
}
