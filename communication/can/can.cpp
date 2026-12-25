/**
 * @file can.cpp
 * @author qingyu
 * @brief CAN driver implementation
 * @version 0.2
 * @date 2026-06-01
 */

#include "can.hpp"
#include "log.hpp"

#pragma message "Compiling Drivers/Communicaiton Can"

/**
 * @brief 初始化 CAN 设备并注册接收过滤器
 * @param dev        CAN 设备
 * @param filter     接收过滤器
 * @param ctrl_mode  控制器模式（默认正常模式）
 */
bool Can::Init(const device *dev, const can_filter &filter, can_mode_t ctrl_mode)
{
    dev_ = dev;
    
    if (!device_is_ready(dev_)) {
        DUST_LOG_ERR("device not ready %s", dev->name);
        return false;
    }

    filter_id_ = can_add_rx_filter(dev_, rx_callback, this, &filter);
    if (filter_id_ < 0) {
        DUST_LOG_ERR("add_rx_filter fail id=0x%x", filter.id);
        return false;
    }

    if (ctrl_mode != CAN_MODE_NORMAL) {
        (void)can_set_mode(dev_, ctrl_mode);
    }

    if (can_start(dev_) != 0) {
        DUST_LOG_ERR("can_start fail %s", dev->name);
        return false;
    }

    can_set_state_change_callback(dev_, state_callback, this);

    DUST_LOG_INF("can ready %s filter=%d", dev->name, filter_id_);
    return true;
}

/**
 * @brief 注册发送完成回调
 */
void Can::SetTxCallback(TxCallback cb, void *user_data)
{
    tx_cb_      = cb;
    tx_cb_data_ = user_data;
}

/**
 * @brief 注册接收回调
 */
void Can::SetRxCallback(RxCallback cb, void *user_data)
{
    rx_cb_      = cb;
    rx_cb_data_ = user_data;
}

/**
 * @brief 发送 CAN 帧（阻塞）
 * @param frame  CAN 帧
 */
bool Can::Send(const can_frame *frame, k_timeout_t timeout)
{
    if (dev_ == nullptr) return false;
    int ret = can_send(dev_, frame, timeout, tx_callback, this);
    if (ret != 0) {
        constexpr uint32_t kTxLogIntervalMs = 10000;
        const uint32_t now_ms = k_uptime_get_32();
        if ((now_ms - last_tx_log_ms_) >= kTxLogIntervalMs) {
            last_tx_log_ms_ = now_ms;
            DUST_LOG_ERR("can_send ret=%d id=0x%x", ret, static_cast<unsigned>(frame->id));
        }
    }
    return ret == 0;
}

/**
 * @brief CAN TX 完成回调（转进外部用户回调）
 */
void Can::tx_callback(const device *dev, int error, void *user_data)
{
    auto *self = static_cast<Can*>(user_data);

    if (self->tx_cb_ != nullptr) {
        self->tx_cb_(dev, error, self->tx_cb_data_);
    }
}

/**
 * @brief CAN RX 回调（转进外部用户回调）
 */
__attribute__((section(".isr")))
void Can::rx_callback(const device *dev, can_frame *frame, void *user_data)
{
    (void)dev;
    auto *self = static_cast<Can*>(user_data);
    if (self->rx_cb_ != nullptr) {
        self->rx_cb_(*frame, self->rx_cb_data_);
    }
}

/**
 * @brief bus-off 恢复（线程侧调用）：无 bus-off 时直接返回
 * @return true=总线可用（未 bus-off 或已重启成功）
 */
bool Can::Recover()
{
    if (dev_ == nullptr || !bus_off_) {
        return dev_ != nullptr;
    }

    (void)can_stop(dev_);

    if (can_start(dev_) != 0) {
        DUST_LOG_ERR("can recover fail %s", dev_->name);
        return false;
    }

    bus_off_ = false;
    DUST_LOG_OK("can %s recovered", dev_->name);

    return true;
}

/**
 * @brief CAN 状态变化回调（中断上下文，只记录，恢复交给线程）
 */
void Can::state_callback(const device *dev, can_state state, can_bus_err_cnt err_cnt, void *user_data)
{
    auto *self = static_cast<Can*>(user_data);

    constexpr uint32_t kStateLogIntervalMs = 10000;
    const uint32_t now_ms = k_uptime_get_32();
    bool should_log = true;
    if (self != nullptr) {
        const bool state_changed = (state != self->last_logged_state_);
        if (!state_changed && (now_ms - self->last_state_log_ms_) < kStateLogIntervalMs) {
            should_log = false;
        } else {
            self->last_logged_state_ = state;
            self->last_state_log_ms_ = now_ms;
        }
    }

    if (should_log) {
        DUST_LOG_ERR("can %s state=%d tx_err=%u rx_err=%u", dev->name, state, err_cnt.tx_err_cnt, err_cnt.rx_err_cnt);
    }

    if (self != nullptr && state == CAN_STATE_BUS_OFF) {
        self->bus_off_ = true;
    }
}
