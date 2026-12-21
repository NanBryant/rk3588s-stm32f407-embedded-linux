#include "stm32f4xx_hal.h"
#include "uart_peer.h"

#define LINK_BAUD 921600U
#define TX_TIMEOUT_MS 30U
#define RX_ERRORS (USART_SR_ORE | USART_SR_NE | USART_SR_FE | USART_SR_PE)

static UART_HandleTypeDef huart1;

/* 在Keil的Watch窗口查看这两个变量。串口只传二进制协议，不能混入printf。 */
struct uart_peer peer;
volatile struct {
    uint32_t ready;
    uint32_t init_error;
    uint32_t rx_bytes;
    uint32_t overrun;
    uint32_t line_errors;
    uint32_t overflow;
} link_stats;

/* USART1中断写入，主循环取出。8位下标自然回绕，留一个空位区分满和空。 */
struct rx_item {
    uint32_t ms;
    uint8_t byte;
};

static volatile struct rx_item fifo[256];
static volatile uint8_t head, tail, rx_fault;

static void fail(uint32_t step)
{
    link_stats.init_error = step;
    for (;;)
        __WFI();
}

void SysTick_Handler(void)
{
    HAL_IncTick();
}

/* 使用内部16MHz时钟。系统与APB2为84MHz，APB1为42MHz。 */
static void clock_init(void)
{
    RCC_OscInitTypeDef osc = {0};
    RCC_ClkInitTypeDef clk = {0};

    __HAL_RCC_PWR_CLK_ENABLE();
    __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE1);
    osc.OscillatorType = RCC_OSCILLATORTYPE_HSI;
    osc.HSIState = RCC_HSI_ON;
    osc.HSICalibrationValue = RCC_HSICALIBRATION_DEFAULT;
    osc.PLL.PLLState = RCC_PLL_ON;
    osc.PLL.PLLSource = RCC_PLLSOURCE_HSI;
    osc.PLL.PLLM = 16U;
    osc.PLL.PLLN = 336U;
    osc.PLL.PLLP = RCC_PLLP_DIV4;
    osc.PLL.PLLQ = 7U;
    if (HAL_RCC_OscConfig(&osc) != HAL_OK)
        fail(2);

    clk.ClockType = RCC_CLOCKTYPE_SYSCLK | RCC_CLOCKTYPE_HCLK |
                    RCC_CLOCKTYPE_PCLK1 | RCC_CLOCKTYPE_PCLK2;
    clk.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
    clk.AHBCLKDivider = RCC_SYSCLK_DIV1;
    clk.APB1CLKDivider = RCC_HCLK_DIV2;
    clk.APB2CLKDivider = RCC_HCLK_DIV1;
    if (HAL_RCC_ClockConfig(&clk, FLASH_LATENCY_2) != HAL_OK)
        fail(3);
}

/* HAL_UART_Init在首次初始化时调用这个函数。PA9发送，PA10接收。 */
void HAL_UART_MspInit(UART_HandleTypeDef *uart)
{
    GPIO_InitTypeDef pin = {0};

    if (uart->Instance != USART1)
        return;

    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_USART1_CLK_ENABLE();

    pin.Pin = GPIO_PIN_9 | GPIO_PIN_10;
    pin.Mode = GPIO_MODE_AF_PP;
    pin.Pull = GPIO_PULLUP;
    pin.Speed = GPIO_SPEED_FREQ_HIGH;
    pin.Alternate = GPIO_AF7_USART1;
    HAL_GPIO_Init(GPIOA, &pin);
}

static void uart_init(void)
{
    huart1.Instance = USART1;
    huart1.Init.BaudRate = LINK_BAUD;
    huart1.Init.WordLength = UART_WORDLENGTH_8B;
    huart1.Init.StopBits = UART_STOPBITS_1;
    huart1.Init.Parity = UART_PARITY_NONE;
    huart1.Init.Mode = UART_MODE_TX_RX;
    huart1.Init.HwFlowCtl = UART_HWCONTROL_NONE;
    huart1.Init.OverSampling = UART_OVERSAMPLING_16;
    if (HAL_UART_Init(&huart1) != HAL_OK)
        fail(4);

    /* 接收寄存器只由下面的中断读取，不再同时启动HAL_UART_Receive_IT。 */
    __HAL_UART_CLEAR_OREFLAG(&huart1);
    HAL_NVIC_SetPriority(USART1_IRQn, 5U, 0U);
    HAL_NVIC_EnableIRQ(USART1_IRQn);
    __HAL_UART_ENABLE_IT(&huart1, UART_IT_ERR);
    __HAL_UART_ENABLE_IT(&huart1, UART_IT_RXNE);
    link_stats.ready = 1;
}

void USART1_IRQHandler(void)
{
    uint32_t sr = USART1->SR;
    uint8_t byte, next;

    if ((sr & (USART_SR_RXNE | RX_ERRORS)) == 0U)
        return;

    /* STM32F4先读SR再读DR，取走数据并清除接收错误标志。 */
    byte = (uint8_t)USART1->DR;
    if (sr & RX_ERRORS) {
        if (sr & USART_SR_ORE)
            link_stats.overrun++;
        if (sr & (USART_SR_NE | USART_SR_FE | USART_SR_PE))
            link_stats.line_errors++;
        rx_fault = 1;
        return;
    }

    link_stats.rx_bytes++;
    next = (uint8_t)(head + 1U);
    if (next == tail) {
        link_stats.overflow++;
        rx_fault = 1;
        return;
    }

    /* 记录收到字节的时刻，避免把主循环处理耗时算成串口空闲。 */
    fifo[head].byte = byte;
    fifo[head].ms = HAL_GetTick();
    head = next;
}

/* 主循环短暂屏蔽中断，只保护队列操作，不在这里解析或发送。 */
static int rx_pop(struct rx_item *out)
{
    int status;

    __disable_irq();
    if (rx_fault) {
        tail = head;
        rx_fault = 0;
        status = -1;
    } else if (head == tail) {
        status = 0;
    } else {
        out->byte = fifo[tail].byte;
        out->ms = fifo[tail].ms;
        tail = (uint8_t)(tail + 1U);
        status = 1;
    }
    __enable_irq();
    return status;
}

int peer_write(const uint8_t *data, size_t size)
{
    /* 一问一答，每次最多72字节。等待发送时接收中断仍可继续入队。 */
    if (size == 0U || size > UART_MAX_FRAME)
        return -1;
    return HAL_UART_Transmit(&huart1, data, (uint16_t)size,
                             TX_TIMEOUT_MS) == HAL_OK ? 0 : -1;
}

#ifdef MOTION_BENCH
/* 本次上电的标识仅用于区分跨复位的旧报文。时钟或数据异常则禁止使能。 */
static uint32_t boot_id(void)
{
    uint32_t start = HAL_GetTick();
    uint32_t value = 0;
    __HAL_RCC_RNG_CLK_ENABLE();
    RNG->CR = RNG_CR_RNGEN;
    while ((uint32_t)(HAL_GetTick() - start) < 10U) {
        uint32_t sr = RNG->SR;
        if (sr & (RNG_SR_CECS | RNG_SR_SECS | RNG_SR_CEIS | RNG_SR_SEIS))
            break;
        if (sr & RNG_SR_DRDY) {
            value = RNG->DR;
            break;
        }
    }
    RNG->CR = 0;
    __HAL_RCC_RNG_CLK_DISABLE();
    return value;
}
#endif

int main(void)
{
    struct rx_item item;

    if (HAL_Init() != HAL_OK)
        fail(1);
    clock_init();
#ifdef MOTION_BENCH
    motion_init(&peer.motion, boot_id());
#endif
    uart_init();

    for (;;) {
        int status = rx_pop(&item);
        if (status > 0) {
#ifdef MOTION_BENCH
            peer_feed_queued(&peer, item.byte, item.ms, HAL_GetTick());
#else
            peer_feed(&peer, item.byte, item.ms);
#endif
        } else if (status < 0) {
            peer_discard_partial(&peer);
        } else {
            /* 没有新数据时仍靠1ms系统节拍处理半帧超时。 */
            peer_idle(&peer, HAL_GetTick());
            __WFI();
        }
    }
}
