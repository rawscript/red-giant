/* Linux AF_PACKET smoke test.  The CI job supplies an isolated veth device,
 * so this never opens a production interface or requires a physical NIC. */
#include "rgtp/rgtp.h"
#include "../helpers/rgtp_test.h"

#include <string.h>

int main(void)
{
    RGTP_ASSERT_OK(rgtp_init());

    rgtp_config_t config = {0};
    config.raw_ethernet = true;
    memcpy(config.eth_iface, "rgtp-veth0", sizeof("rgtp-veth0"));

    rgtp_socket_t* socket = NULL;
    RGTP_ASSERT_OK(rgtp_socket_create(&config, &socket));
    uint16_t port = UINT16_MAX;
    if (socket) {
        RGTP_ASSERT_OK(rgtp_socket_get_port(socket, &port));
        RGTP_ASSERT(port == 0, "raw Ethernet sockets must not expose a UDP port");
    }
    rgtp_socket_destroy(socket);

    RGTP_PRINT_RESULTS();
    return rgtp_test_failures ? 1 : 0;
}
