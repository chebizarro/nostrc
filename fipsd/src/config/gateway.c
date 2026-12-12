/* Schema at libfips-core/UPSTREAM.md pin; defaults verified against
 * docs/reference/configuration.md and src/config. No parser in the core. */
#include "internal.h"

static const cfg_field schema_gateway_dns[] = {
    S("listen","\"[::1]:5365\""),
    S("upstream","\"[::1]:5354\""),
    U32("ttl","60"),
    END
};
/* Removed upstream (381f1f8d deprecated, cf3eade6 removed): never applied.
 * Still accepted so configs that set them load; the section and its keys have
 * no defaults, so an unset one is absent and nothing writes it back.
 * fips-gateway warns per key set. */
static const cfg_field schema_gateway_conntrack[] = {
    U("tcp_established",NULL),
    U("udp_timeout",NULL),
    U("udp_assured",NULL),
    U("icmp_timeout",NULL),
    END
};
static const cfg_field schema_gateway_port_forwards[] = {
    U16("listen_port","!"),
    E("proto","!","tcp|udp"),
    S("target","!"),
    END
};
const cfg_field cfg_gateway[] = {
    B("enabled","false"),
    S("pool","!"),
    S("lan_interface","!"),
    B("global_prefix","false"),
    U("pool_grace_period","60"),
    M("dns",schema_gateway_dns),
    O("conntrack",schema_gateway_conntrack), /* absent unless set, as upstream never serializes it */
    A("port_forwards",schema_gateway_port_forwards),
    END
};
