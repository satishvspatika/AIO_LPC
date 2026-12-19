/* CTRL v1.19: the solar charger's line (LPC845 main.c USART1_IRQHandler, as it stands) with noise and
 * over-long messages: nothing written past gc_recv_buf1. See bench/host_tests.sh. */
#include <stdio.h>
#include <string.h>
#define RBUF_SIZE 120
#define kUSART_RxReady 1
enum {WAITING_FOR_STX1, RECEIVING_CMD1, CMD_RECVD1};
static struct { int STAT; char RXDAT; } u1, *LPC845_UART1 = &u1;
static int recv_cnt1, uart_recv_state1, pckt_recvd;
static struct { char gc_recv_buf1[32]; char after[96]; } m;
#define gc_recv_buf1 m.gc_recv_buf1
#include "solar_rx.inc"
static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
static void feed(const char *s) { for (; *s; s++) { u1.STAT = 1; u1.RXDAT = *s; USART1_IRQHandler(); } }
static int untouched(void) { for (size_t i = 0; i < sizeof(m.after); i++) if (m.after[i] != 0x55) return 0; return 1; }

int main(void)
{
    memset(m.after, 0x55, sizeof(m.after));
    feed("noise$BC,1234,0987;");
    CHECK(pckt_recvd == 1 && memcmp(gc_recv_buf1, "$BC,1234,0987;", 14) == 0);
    uart_recv_state1 = WAITING_FOR_STX1; pckt_recvd = 0;
    char lng[300]; memset(lng, 'x', sizeof(lng)); lng[0] = '$'; lng[299] = 0;
    feed(lng);
    CHECK(untouched()); CHECK(pckt_recvd == 0);
    char edge[34]; memset(edge, 'y', 33); edge[0] = '$'; edge[31] = ';'; edge[32] = 0;  /* ends on the last byte */
    feed(edge); CHECK(untouched());
    uart_recv_state1 = WAITING_FOR_STX1; pckt_recvd = 0;
    feed("$BN,1300,0000;");
    CHECK(pckt_recvd == 1 && memcmp(gc_recv_buf1, "$BN,1300,0000;", 14) == 0);
    printf("%s: solar_rx_test, %d checks\n", fails ? "FAILED" : "ALL PASS", checks);
    return fails != 0;
}
