#ifndef C2500_AGS_CSCE_H
#define C2500_AGS_CSCE_H

#include "../bus.h"
#include "../state.h"

const io_region *ags_csce_region(const uint8_t mac[6]);
void ags_csce_reset(void);
void ags_csce_state(state *s);

#endif
