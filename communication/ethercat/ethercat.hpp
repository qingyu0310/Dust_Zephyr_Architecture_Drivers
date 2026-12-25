/**
 * @file ethercat.hpp
 * @author qingyu
 * @brief EtherCAT 从站业务入口（模板门面）
 * @version 2.1
 * @date 2026-11-07
 *
 * 收发 PDO 的业务类型由模板参数固定，核心只认字节与字数。
 * 模板成员函数必须对被实例化单元可见，因此实现内联在本文件。
 *
 * # 例程
 *
 * ```cpp
 * struct PdoOutputs { uint32_t counter[64]; };
 * struct PdoInputs  { uint32_t counter[64]; };
 *
 * static ecat::EcatEscHpm esc {};
 * static ::PhyRtl8201f phy0 {};
 * static ecat::EthercatSlave<PdoOutputs, PdoInputs> slave {};
 *
 * bool thread_init()
 * {
 *     return slave.Init(esc, { { 0, phy0 } });
 * }
 *
 * static TaskResult Task(void* context)
 * {
 *     PdoInputs inputs {};
 *
 *     inputs.counter[0] = counter++;
 *     slave.SetInputs(inputs);
 *     slave.Poll();      // 单拍，立刻返回
 *
 *     const PdoOutputs& outputs = slave.Outputs();
 *     return TaskResult::Continue;
 * }
 * ```
 *
 * @copyright Copyright (c) 2026
 *
 */

#pragma once

#include <cstdint>
#include <cstring>

#include <zephyr/kernel.h>

#include "ecat_device.hpp"
#include "ecat_phy.hpp"
#include "ecat_esc.hpp"
#include "ecat_profile.hpp"
#include "spec/ecat_limits.hpp"

namespace ecat {

/**
 * @brief 真实端口与 PHY 实体，实体由 trd 持有
 */
struct PhyPort
{
	uint8_t  port = 0;			// 真实 ESC 端口号
	EcatPhy* device = nullptr;	// PHY 实体，寿命覆盖从站
};

/**
 * @brief EtherCAT 从站
 * @tparam Rx 主站→从站业务结构体
 * @tparam Tx 从站→主站业务结构体
 */
template <typename Rx, typename Tx>
class EthercatSlave final
{
public:
	using Profile = SlaveProfile<Rx, Tx>;
	using InputCallback  = void (*)(Tx& inputs);			// 映射前更新输入快照，可在中断上下文调用
	using OutputCallback = void (*)();						// SM2 输出到达回调（PDI ISR 上下文，用于唤醒线程）
	using Sync0Callback  = void (*)();						// DC SYNC0 脉冲回调（ISR 上下文，用于锁相唤醒线程）

	EthercatSlave() = default;
	~EthercatSlave() = default;

	EthercatSlave(const EthercatSlave&) = delete;
	EthercatSlave& operator=(const EthercatSlave&) = delete;

	/**
	 * @brief 初始化协议栈与硬件
	 * @param esc  ESC 实体，寿命覆盖从站运行期
	 * @param phys 真实端口与 PHY 实体，按端口下标排列，空口传 nullptr
	 * @param input_callback 可选，TxPDO 映射前在关中断区调用，只允许读写快照
	 * @return true=成功
	 */
	bool Init(EcatEsc* esc, EcatPhy* const* phys, InputCallback input_callback = nullptr, OutputCallback output_callback = nullptr, Sync0Callback sync0_callback = nullptr)
	{
		if (device_.IsReady() || esc == nullptr) {
			return true;
		}

		DeviceProfile profile {};

		profile.rx_bytes = Profile::kRxBytes;
		profile.tx_bytes = Profile::kTxBytes;
		profile.rx_words = Profile::kRxWords;
		profile.tx_words = Profile::kTxWords;

		// 先准备协议栈并打开 ESC（不带事件），MDIO 通道此时才可用
		if (!device_.Prepare(esc, profile)) {
			return false;
		}

		esc_ = esc;
		phy_count_ = 0;

		PhyConfig cfg {};

		cfg.advertise = 0x0100;
		cfg.autoneg   = true;

		// PHY 在事件开启前初始化：失败时逆序清理，不留下可运行的 Device
		for (uint8_t port = 0; port < kPortCount; ++port)
		{
			phys_[port] = phys[port];

			if (phys_[port] == nullptr) {
				continue;
			}

			++phy_count_;
			cfg.mdio_address = esc->GetPhyAddress(port);

			if (!phys_[port]->Init(*esc, cfg)) {
				device_.Disable();
				return false;
			}
		}

		// 业务回调与 PHY 全部就绪后才发布 ready 并开中断
		input_callback_  = input_callback;
		output_callback_ = output_callback;
		sync0_callback_  = sync0_callback;
		device_.SetOutputSink   (OnOutput,  this);
		device_.SetInputSource  (FillInput, this);
		device_.SetSync0Callback(OnSync0,   this);

		if (!device_.Start()) {
			device_.Disable();
			return false;
		}

		next_link_poll_ = 0;
		return true;
	}

	/**
	 * @brief 推一拍（单拍，立刻返回）
	 * @return true=仍在运行
	 */
	bool Poll()
	{
		if (!device_.IsReady()) {
			return false;
		}

		const int64_t now = k_uptime_get();

		if (now >= next_link_poll_)
		{
			for (uint8_t port = 0; port < kPortCount; ++port)
			{
				EcatPhy* phy = phys_[port];

				if (phy == nullptr) {
					link_up_[port] = false;
					continue;
				}

				bool up = false;

				if (phy->LinkUp(*esc_, up)) {
					esc_->SetLinkState(port, up);
				} else {
					up = false;
					esc_->SetLinkState(port, false);
				}
				link_up_[port] = up;
			}
			next_link_poll_ = now + kLinkPollMs;
		}

		return device_.Poll();
	}

	/**
	 * @brief 停用协议栈
	 */
	void Disable() { device_.Disable(); }

	bool    IsReady()   const { return device_.IsReady(); }					// 初始化是否完成
	AlState State()     const { return device_.State();   }					// 当前 AL 状态

	uint32_t Sm2Count() const { return device_.Sm2Count(); }				// 主站写入 SM2 累计次数
	uint32_t Sm3Count() const { return device_.Sm3Count(); }				// 主站读走 SM3 累计次数

	/**
	 * @brief 最近一帧主站数据
	 * @return 业务镜像（PDI ISR 写入）
	 */
	const Rx& Outputs() const { return outputs_; }

	/**
	 * @brief 读取指定端口 PHY 的当前链路状态，不等待周期刷新
	 * @param port ESC 端口号
	 * @return true=链路正常，false=断链、端口未连接或读取失败
	 */
	bool LinkUp(uint8_t port)
	{
		if (!device_.IsReady() || port >= kPortCount || phys_[port] == nullptr) {
			return false;
		}

		bool up = false;
		return phys_[port]->LinkUp(*esc_, up) && up;
	}

	bool IsLinkUp(uint8_t port) const { return port < kPortCount && link_up_[port]; }	// 最近一次轮询到的链路状态

	/**
	 * @brief 写入待发数据
	 * @param inputs 业务数据（线程侧），下一拍由 PDI ISR 拷出
	 */
	void SetInputs(const Tx& inputs) { inputs_ = inputs; }

	bool IsDcActive() const { return device_.IsDcActive(); }		// 当前是否处于 DC 同步模式
	uint32_t ReadEsc32(uint16_t addr) const
	{
		if (esc_ == nullptr) {
			return 0U;
		}
		uint8_t b[4] {};
		esc_->Read(addr, b, sizeof(b));
		return static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) |
		       (static_cast<uint32_t>(b[2]) << 16) | (static_cast<uint32_t>(b[3]) << 24);
	}
	bool RequestFaultReport() { return device_.RequestFaultReport(); }		// 输出保存的首次故障
	void ClearFaultReport()   { device_.ClearFaultReport(); 		 }		// 清除保存现场，允许保存下一次故障

private:
	/**
	 * @brief 主站数据到达（PDI ISR 上下文），拷进业务镜像
	 * @param context 从站实例
	 * @param data    主站发来的字节
	 * @param length  字节数
	 */
	static void OnOutput(void* context, const uint8_t* data, uint16_t length)
	{
		if (length != Profile::kRxBytes) {
			return;
		}

		auto* self = static_cast<EthercatSlave*>(context);
		std::memcpy(&self->outputs_, data, Profile::kRxBytes);

		if (self->output_callback_ != nullptr) {
			self->output_callback_();
		}
	}

	/**
	 * @brief 待发数据取走（PDI ISR 上下文），从业务镜像拷出
	 * @param context 从站实例
	 * @param data    目标缓冲
	 * @param length  字节数
	 */
	static void FillInput(void* context, uint8_t* data, uint16_t length)
	{
		if (length != Profile::kTxBytes) {
			return;
		}

		auto* self = static_cast<EthercatSlave*>(context);

		if (self->input_callback_ == nullptr) {
			std::memcpy(data, &self->inputs_, Profile::kTxBytes);
			return;
		}

		// Poll 也可能触发映射，刷新与拷贝期间不能被 PDI 打断。
		const unsigned int key = irq_lock();
		self->input_callback_(self->inputs_);
		std::memcpy(data, &self->inputs_, Profile::kTxBytes);
		irq_unlock(key);
	}

	static void OnSync0(void* context)
	{
		auto* self = static_cast<EthercatSlave*>(context);
		if (self->sync0_callback_ != nullptr) {
			self->sync0_callback_();
		}
	}

	InputCallback  input_callback_  = nullptr;	// 映射前刷新业务输入
	OutputCallback output_callback_ = nullptr;	// SM2 输出到达后唤醒业务线程
	Sync0Callback  sync0_callback_  = nullptr;	// DC SYNC0 脉冲回调
	EcatEsc*   esc_ = nullptr;					// ESC 硬件，Init 时绑定
	EcatPhy*   phys_[kPortCount] = {};			// 各端口 PHY，按真实端口下标，空口为 nullptr
	bool       link_up_[kPortCount] = {};		// 各端口最近一次轮询到的链路状态
	uint8_t    phy_count_ = 0;					// 实际挂接的 PHY 数
	EcatDevice device_  {};						// 协议栈组合根
	Rx         outputs_ {};						// 主站→从站业务镜像
	Tx         inputs_  {};						// 从站→主站业务镜像
	int64_t    next_link_poll_ = 0;				// 下次链路刷新时刻（ms）
};

}
