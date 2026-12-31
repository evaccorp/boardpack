#include "engine/net/bridge_rules/rules_shims.h"
#include "engine/net/bridge_rules/rules_c_common.h"

#define GO_N 19
#define GO_MAX_PLY 520
#define BP_GO_STATE BpGo19State
#define BP_GO_FN(x) bp_rule_go19_##x

#include "engine/net/bridge_rules/rules_go_impl.inc"
