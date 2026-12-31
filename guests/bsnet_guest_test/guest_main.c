/* Exercises the BriansSoftwareNet drivers and network stack as a bare-metal
 * ARM64 guest: keyboard and network probing, DHCP and ARP. CI looks for the
 * PASS line. */
#include "bs_net.h"
#include "uart.h"
#include "virtio_kbd.h"
#include "virtio_net.h"

#define UART_DR (*(volatile uint32_t *)0x09000000)
#define UART_FR (*(volatile uint32_t *)0x09000018)

void uart_putc(char c) {
    while (UART_FR & (1u << 5)) {}
    UART_DR = (uint8_t)c;
}

void uart_puts(const char *s) {
    for (; *s; s++) {
        if (*s == '\n') uart_putc('\r');
        uart_putc(*s);
    }
}

int uart_getc_nonblocking(void) {
    return (UART_FR & (1u << 4)) ? -1 : (int)(UART_DR & 0xFF);
}

static int failures;

static void check(const char *what, int ok) {
    uart_puts(ok ? "[Guest Test] ok:   " : "[Guest Test] FAIL: ");
    uart_puts(what);
    uart_puts("\n");
    failures += !ok;
}

void guest_main(void) {
    static const bs_net_nic_ops_t ops = {
        .send_frame = virtio_net_send,
        .recv_frame = virtio_net_recv,
        .get_mac = virtio_net_get_mac,
        .log = uart_puts,
    };

    uart_puts("\n[Guest Test] BriansSoftwareNet ARM64 guest\n");
    virtio_kbd_init();
    check("no key pressed after keyboard init", virtio_kbd_poll_key() == -1);

    if (virtio_net_init() != 0) {
        check("virtio-net found", 0);
    } else {
        bs_net_init(&ops);
        const bs_net_config_t *cfg = bs_net_get_config();
        uint8_t mac = 0;
        for (int i = 0; i < 6; i++) mac |= cfg->gw_mac[i];

        char text[20];
        bs_net_format_ip(cfg->gateway_ip, text);
        check("DHCP lease", cfg->dhcp_bound);
        check("address is in 10.0.2.0/24", (cfg->local_ip & 0xFFFFFF00u) == 0x0A000200u);
        check("gateway answers ARP", mac != 0);
        uart_puts("[Guest Test] gateway ");
        uart_puts(text);
        uart_puts("\n");
    }
    uart_puts(failures ? "[Guest Test] FAILED\n" : "[Guest Test] PASS\n");
}
