#pragma once

#include <saitypes.h>
#include <saisamplepacket.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct sflow_samplepacket_obj_{
    sai_uint32_t            sample_rate;
    sai_samplepacket_type_t type;
    sai_samplepacket_mode_t mode;
} sflow_samplepacket_obj_t;

typedef struct vpp_sflow_port_state_ {
    bool     enable;
    uint32_t rate;
    uint32_t direction;
} vpp_sflow_port_state_t;

#ifdef __cplusplus
}
#endif