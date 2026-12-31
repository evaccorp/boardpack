#include "engine/net/bridge_rules/rules_shims.h"
#include "engine/net/bridge_rules/rules_c_common.h"

#define GO_N 9
#define GO_MAX_PLY 200
#define BP_GO_STATE BpGo9State
#define BP_GO_FN(x) bp_rule_go9_##x

#include "engine/net/bridge_rules/rules_go_impl.inc"
