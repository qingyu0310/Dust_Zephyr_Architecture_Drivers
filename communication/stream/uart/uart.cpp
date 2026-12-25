/**
 * @file uart.cpp
 * @author qingyu
 * @brief UART DMA 驱动实现
 * @version 0.5
 * @date 2026-07-23
 */

#include "uart.hpp"
#include <string.h>
#include "log.hpp"


#pragma message "Compiling Drivers/Communication Uart DMA"

/**
 * @brief UART DMA 事件回调
 *
 * 处理 Zephyr 异步 UART 驱动的事件：数据就绪、缓冲交换、接收停用、发送完成。
 * 数据就绪时存入 BipBuffer，通过信号量通知等待线程。
 *
 * switch 只做分发，goto 跳到各自独立的处理段，处理段与 switch 在同一作用域，
 * 因此能直接用 self / dev / evt，也不必为每个事件建一个只调用一次的 lambda。
 *
 * 这个写法只适用于「事件分支彼此独立、每段十几行以内、共享同一套上下文」的
 * 单点分发。不要推广到别处：分支之间要共享状态机、需要中途合并出口、或者
 * 处理段超过一屏时，应当拆成独立函数，goto 会让控制流变难跟。
 *
 * 维护注意：每个标签段必须自己 return，漏写会顺序执行滑进下一段。
 *
 * @param dev       UART 设备
 * @param evt       异步事件
 * @param user_data UartDma 实例指针
 */
void uart_dma_callback(const struct device* dev, struct uart_event* evt, void* user_data)
{
    auto* self = static_cast<UartDma*>(user_data);

    switch (evt->type)
    {
        case UART_RX_RDY:           goto l_rx_rdy;
        case UART_RX_BUF_REQUEST:   goto l_buf_request;
        case UART_RX_BUF_RELEASED:  goto l_buf_released;
        case UART_RX_DISABLED:      goto l_rx_disabled;
        case UART_TX_DONE:          goto l_tx_done;
        default:                    return;
    }

l_rx_rdy:
    {
        const uint16_t len = evt->data.rx.len;
        if (len == 0) {
            return;
        }

        const uint8_t* data = evt->data.rx.buf + evt->data.rx.offset;

        if (self->config_.base_cfg.rx_cb) {
            self->config_.base_cfg.rx_cb(const_cast<uint8_t*>(data), len);
            return;
        }

        // shell 接收诊断：字节打包成数值快照，不把 DMA 缓冲指针交给异步日志。
        uint32_t head = 0;
        for (uint16_t i = 0; i < len && i < 4; ++i) {
            head = (head << 8) | data[i];
        }

        unsigned key = irq_lock();
        uint8_t* p = self->rx_bip_.Reserve(len);
        if (p) {
            memcpy(p, data, len);
            self->rx_bip_.Commit(len);
        }
        irq_unlock(key);
        k_sem_give(&self->sem_);
        return;
    }

l_buf_request:
    {
        const int next = self->buf_free_[0] ? 0 : (self->buf_free_[1] ? 1 : -1);
        if (next >= 0) {
            self->buf_free_[next] = false;
            self->cur_buf_ = next;
            uart_rx_buf_rsp(dev, self->dma_buf_[next], UartDma::kMaxBufSize);
        }
        return;
    }

l_buf_released:
    {
        if (evt->data.rx_buf.buf == self->dma_buf_[0]) {
            self->buf_free_[0] = true;
        } else if (evt->data.rx_buf.buf == self->dma_buf_[1]) {
            self->buf_free_[1] = true;
        }
        return;
    }

l_rx_disabled:
    {
        self->cur_buf_ = 0;
        self->buf_free_[0] = true;
        self->buf_free_[1] = true;

        if (!atomic_get(&self->restart_on_disabled_)) {
            atomic_set(&self->ready_, 0);
            return;
        }

        const int32_t timeout = self->config_.base_cfg.rx_timeout;
        const int ret = uart_rx_enable(dev, self->dma_buf_[0], UartDma::kMaxBufSize, timeout);
        atomic_set(&self->ready_, ret < 0 ? 0 : 1);
        return;
    }

l_tx_done:
    {
        atomic_set(&self->tx_busy_, 0);
        if (self->config_.base_cfg.tx_cb) {
            self->config_.base_cfg.tx_cb();
        }
        return;
    }
}

/**
 * @brief 初始化 UART DMA 驱动
 *
 * 注册异步回调、应用线配置、启动 DMA 接收。
 *
 * @param dev UART 设备
 * @param cfg 配置（线参数、回调、超时）
 * @return true 初始化成功
 */
namespace {
constexpr uint8_t kUartDmaPoolCount = 4;
#if defined(CONFIG_SOC_FAMILY_HPM)
__attribute__((section("AHB_SRAM"), aligned(32)))
#endif
uint8_t g_uart_dma_pool[kUartDmaPoolCount][3][256];
uint8_t g_uart_dma_pool_used = 0;
} // namespace

bool UartDma::Init(const struct device* dev, const Config& cfg)
{
    dev_    = dev;
    config_ = cfg;
    Reset();

    if (!device_is_ready(dev_)) {
        DUST_LOG_ERR("device not ready %s", dev->name);
        return false;
    }

    if (dma_buf_[0] == nullptr) {
        const unsigned int key = irq_lock();
        if (g_uart_dma_pool_used < kUartDmaPoolCount) {
            const uint8_t idx = g_uart_dma_pool_used++;
            irq_unlock(key);
            dma_buf_[0] = g_uart_dma_pool[idx][0];
            dma_buf_[1] = g_uart_dma_pool[idx][1];
            tx_buf_     = g_uart_dma_pool[idx][2];
        } else {
            irq_unlock(key);
            DUST_LOG_ERR("uart dma pool exhausted %s", dev->name);
            return false;
        }
    }

    int ret = uart_callback_set(dev_, uart_dma_callback, this);
    if (ret < 0) {
        DUST_LOG_ERR("callback_set fail %d", ret);
        return false;
    }

    if (!ApplyLineConfig()) {
        DUST_LOG_ERR("uart_configure failed");
        return false;
    }

    ret = uart_rx_enable(dev_, dma_buf_[0], kMaxBufSize, config_.base_cfg.rx_timeout);
    if (ret < 0) {
        DUST_LOG_ERR("rx_enable fail %d", ret);
        return false;
    }

    buf_free_[0] = false;
    atomic_set(&ready_, 1);
    DUST_LOG_INF("uart dma ready %s", dev->name);
    return true;
}

/**
 * @brief 从接收缓冲读取数据
 *
 * @param buf     输出缓冲区
 * @param max_len 最大读取长度
 * @return 实际读取字节数，无数据返回 0
 */
uint16_t UartDma::Read(uint8_t* buf, uint16_t max_len)
{
    uint32_t size;
    uint8_t* data = rx_bip_.GetContiguousReadBlock(size);
    if (!data || size == 0) return 0;

    uint16_t cnt = (max_len < size) ? max_len : size;
    memcpy(buf, data, cnt);
    rx_bip_.Decommit(cnt);
    return cnt;
}

/**
 * @brief DMA 异步发送
 *
 * 拷贝数据到发送缓冲后提交 DMA 发送。上一帧未完成时返回 false。
 *
 * @param data 发送数据
 * @param len  数据长度
 * @return true 提交成功
 */
bool UartDma::Send(const uint8_t* data, uint32_t len)
{
    if (!atomic_get(&ready_)) {
        DUST_LOG_ERR("send not ready");
        return false;
    }
    if (len == 0 || !tx_buf_) {
        DUST_LOG_ERR("send invalid len=%u tx_buf=%p", len, tx_buf_);
        return false;
    }

    if (atomic_get(&tx_busy_)) {
        DUST_LOG_ERR("send busy");
        return false;
    }

    memcpy(tx_buf_, data, len);

    atomic_set(&tx_busy_, 1);
    if (uart_tx(dev_, tx_buf_, len, 0) != 0)
    {
        DUST_LOG_ERR("uart_tx fail len=%u", len);
        atomic_set(&tx_busy_, 0);
        return false;
    }
    return true;
}

/**
 * @brief 重新启动 DMA 接收（Stop + SetLineConfig 后调用）
 */
bool UartDma::StartRx()
{
    int ret = uart_rx_enable(dev_, dma_buf_[0], kMaxBufSize, config_.base_cfg.rx_timeout);
    if (ret < 0) {
        DUST_LOG_ERR("rx_enable fail %d", ret);
        return false;
    }

    buf_free_[0] = false;
    atomic_set(&ready_, 1);
    return true;
}

/**
 * @brief 停止 DMA 接收
 * @return true 停止成功（DMA 已停、ready_ 清 0）
 */
bool UartDma::StopRx()
{
    k_spinlock_key_t key = k_spin_lock(&lock_);

    bool stopped = (uart_rx_disable(dev_) == 0);
    if (stopped) {
        atomic_set(&ready_, 0);
    }
    k_spin_unlock(&lock_, key);
    return stopped;
}

/**
 * @brief 原子协议切换 — 停止接收 → 改线参数 → 重启接收
 *
 * 切换期间置 restart_on_disabled_ = 0，使 on_rx_disabled 不会自动重启 RX，
 * 避免与显式 Stop/Start 冲突（重复 enable、FIFO 反复清空、运行中改波特率）。
 * 任何失败路径都会恢复 restart_on_disabled_，保住异常自动恢复通道。
 *
 * @param cfg 新的线参数（波特率/校验/停止位等）
 * @return true 配置并重启成功
 */
bool UartDma::Reconfigure(const uart_config& cfg)
{
    atomic_set(&restart_on_disabled_, 0);

    bool stopped = StopRx();
    if (!stopped) {
        atomic_set(&restart_on_disabled_, 1);
        DUST_LOG_ERR("Reconfigure: rx_disable failed");
        return false;
    }

    rx_bip_.Reset();                                // 丢弃旧配置残留数据，防污染新协议探测

    config_.line_cfg = cfg;
    bool cfg_ok = ApplyLineConfig();
    if (!cfg_ok) {
        DUST_LOG_ERR("Reconfigure: uart_configure failed");
    }

    atomic_set(&restart_on_disabled_, 1);

    bool rx_ok = StartRx();
    if (!rx_ok) {
        DUST_LOG_ERR("Reconfigure: StartRx failed");
    }
    return cfg_ok && rx_ok;
}

/**
 * @brief 设置波特率（仅停止状态下可用）
 *
 * @param baud 波特率
 */
void UartDma::SetBaudrate(uint32_t baud)
{
    k_spinlock_key_t key = k_spin_lock(&lock_);

    if (atomic_get(&ready_)) {
        k_spin_unlock(&lock_, key);
        DUST_LOG_ERR("cannot set baudrate while uart is running");
        return;
    }

    config_.line_cfg.baudrate = baud;
    k_spin_unlock(&lock_, key);

    if (!ApplyLineConfig()) {
        DUST_LOG_ERR("uart_configure failed");
    }
}

/**
 * @brief 设置全部线参数（仅停止状态下可用）
 *
 * @param cfg 完整的 uart_config
 */
void UartDma::SetLineConfig(const uart_config& cfg)
{
    k_spinlock_key_t key = k_spin_lock(&lock_);

    if (atomic_get(&ready_)) {
        k_spin_unlock(&lock_, key);
        DUST_LOG_ERR("cannot set line config while uart is running");
        return;
    }

    config_.line_cfg = cfg;
    k_spin_unlock(&lock_, key);

    if (!ApplyLineConfig()) {
        DUST_LOG_ERR("uart_configure failed");
    }
}

/**
 * @brief 应用线参数配置到硬件
 * @return true 配置成功
 */
bool UartDma::ApplyLineConfig()
{
    const auto& lc = config_.line_cfg;

    if (lc.baudrate == 0) {
        DUST_LOG_ERR("line_cfg: not fully initialized");
        return false;
    }

    return uart_configure(dev_, &config_.line_cfg) == 0;
}
