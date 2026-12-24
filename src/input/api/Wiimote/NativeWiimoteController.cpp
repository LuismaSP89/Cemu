#include "input/api/Wiimote/NativeWiimoteController.h"

#include "input/api/Wiimote/WiimoteControllerProvider.h"
#include "input/api/Wiimote/WiimoteBattery.h"

#include <pugixml.hpp>

NativeWiimoteController::NativeWiimoteController(size_t index)
	: base_type(fmt::format("{}", index), fmt::format("Controller {}", index + 1)), m_index(index)
{
	m_settings.motion = true;
}

void NativeWiimoteController::save(pugi::xml_node& node)
{
	base_type::save(node);
	node.append_child("speaker_volume").text().set(get_speaker_volume());
	node.append_child("dolphinbar_speaker_compatibility").text().set(get_speaker_compatibility());

	node.append_child("packet_delay").append_child(pugi::node_pcdata).set_value(
		fmt::format("{}", m_packet_delay).c_str());
}

void NativeWiimoteController::load(const pugi::xml_node& node)
{
	base_type::load(node);
	if (const auto volume = node.child("speaker_volume")) set_speaker_volume(static_cast<uint8>(std::clamp(volume.text().as_int(64), 0, 127)));
	set_speaker_compatibility(node.child("dolphinbar_speaker_compatibility").text().as_bool(false));

	if (const auto value = node.child("packet_delay"))
		m_packet_delay = ConvertString<uint32>(value.child_value());
}

bool NativeWiimoteController::connect()
{
	if (is_connected())
	{
		m_provider->set_packet_delay(m_index,m_packet_delay);
		return true;
	}

	if (!m_provider->is_registered_device(m_index))
	{
		m_provider->get_controllers();
	}

	if (m_provider->is_connected(m_index))
	{
		m_provider->set_packet_delay(m_index, m_packet_delay);
		m_provider->set_led(m_index, m_player_index);
		return true;
	}

	return false;
}

bool NativeWiimoteController::is_connected()
{
	return m_provider->is_connected(m_index);
}

void NativeWiimoteController::set_player_index(size_t player_index)
{
	// The first call always reaches the provider, even for player 1 (index 0, the initial value):
	// the provider has to know the LED of this remote to put it back after a reconnection.
	const bool first = !m_led_assigned.exchange(true);
	if (m_player_index.exchange(player_index) == player_index && !first) return;
	m_provider->set_led(m_index, player_index);
}

NativeWiimoteController::Extension NativeWiimoteController::get_extension() const
{
	Extension result = None;
	const auto snapshot = m_provider->get_state_snapshot(m_index);
	const auto& ext = snapshot->m_extension;
	if (std::holds_alternative<NunchuckData>(ext))
		result = Nunchuck;
	else if (std::holds_alternative<ClassicData>(ext))
		result = Classic;

	return result;
}

bool NativeWiimoteController::is_mpls_attached() const
{
	return m_provider->get_state_snapshot(m_index)->m_motion_plus.has_value();
}

bool NativeWiimoteController::has_position()
{
	const auto snapshot = m_provider->get_state_snapshot(m_index);
	const auto& state = *snapshot;
	return state.ir_camera.m_positionVisibility != PositionVisibility::NONE;
}

glm::vec2 NativeWiimoteController::get_position()
{
	const auto snapshot = m_provider->get_state_snapshot(m_index);
	const auto& state = *snapshot;
	return state.ir_camera.position;
}

glm::vec2 NativeWiimoteController::get_prev_position()
{
	const auto snapshot = m_provider->get_state_snapshot(m_index);
	const auto& state = *snapshot;
	return state.ir_camera.m_prev_position;
}
PositionVisibility NativeWiimoteController::GetPositionVisibility()
{
	const auto snapshot = m_provider->get_state_snapshot(m_index);
	const auto& state = *snapshot;
	return state.ir_camera.m_positionVisibility;
}

bool NativeWiimoteController::has_low_battery()
{
	const auto snapshot = m_provider->get_state_snapshot(m_index);
	const auto& state = *snapshot;
	return HAS_FLAG(state.flags, kBatteryEmpty);
}

std::optional<uint8> NativeWiimoteController::battery_percent() const
{
	if (!m_provider->is_connected(m_index)) return std::nullopt;
	const auto snapshot = m_provider->get_state_snapshot(m_index);
	const auto& state = *snapshot;
	return state.battery_known ? std::optional<uint8>{WiimoteBattery::Percent(state.battery_level)} : std::nullopt;
}

void NativeWiimoteController::start_rumble()
{
	if (m_settings.rumble < 1.0f)
	{
		return;
	}

	m_provider->set_rumble(m_index, true);
}

void NativeWiimoteController::stop_rumble()
{
	m_provider->set_rumble(m_index, false);
}

MotionSample NativeWiimoteController::get_motion_sample()
{
	const auto snapshot = m_provider->get_state_snapshot(m_index);
	const auto& state = *snapshot;
	return state.motion_sample;
}

WiimoteKpadMotion::Sample NativeWiimoteController::get_kpad_motion() const
{
	const auto snapshot = m_provider->get_state_snapshot(m_index);
	const auto& state = *snapshot;
	auto sample = state.kpad_motion.GetSample();
	const auto scale = state.m_calib_acceleration.gravity - state.m_calib_acceleration.zero;
	if (scale.x && scale.y && scale.z)
	{
		sample.acceleration = {-state.m_acceleration.x / float(scale.x),
			-state.m_acceleration.z / float(scale.z), state.m_acceleration.y / float(scale.y)};
		const auto& ir = state.ir_camera;
		const auto& a = ir.dots[ir.indices.first];
		const auto& b = ir.dots[ir.indices.second];
		sample.ir = WiimoteIrReference::Read({a.raw.x, a.raw.y, a.visible},
			{b.raw.x, b.raw.y, b.visible}, sample.acceleration);
	}
	return sample;
}

MotionSample NativeWiimoteController::get_nunchuck_motion_sample() const
{
	const auto snapshot = m_provider->get_state_snapshot(m_index);
	const auto& state = *snapshot;
	if (std::holds_alternative<NunchuckData>(state.m_extension))
	{
		return std::get<NunchuckData>(state.m_extension).motion_sample;
	}

	return {};
}

glm::vec2 NativeWiimoteController::get_nunchuck_axis() const
{
	const auto snapshot = m_provider->get_state_snapshot(m_index);
	const auto& state = *snapshot;
	if (std::holds_alternative<NunchuckData>(state.m_extension))
	{
		return std::get<NunchuckData>(state.m_extension).axis;
	}

	return {};
}

std::optional<MotionPlusData> NativeWiimoteController::get_motion_plus_data() const
{
	const auto snapshot = m_provider->get_state_snapshot(m_index);
	const auto& state = *snapshot;
	return state.m_motion_plus_active ? state.m_motion_plus : std::nullopt;
}

std::string NativeWiimoteController::get_button_name(uint64 button) const
{
	switch (button)
	{
	case kWiimoteButton_A: return "A";
	case kWiimoteButton_B: return "B";

	case kWiimoteButton_One: return "1";
	case kWiimoteButton_Two: return "2";

	case kWiimoteButton_Plus: return "+";
	case kWiimoteButton_Minus: return "-";

	case kWiimoteButton_Home: return "HOME";

	case kWiimoteButton_Up: return "UP";
	case kWiimoteButton_Down: return "DOWN";
	case kWiimoteButton_Left: return "LEFT";
	case kWiimoteButton_Right: return "RIGHT";

	// nunchuck
	case kWiimoteButton_C: return "C";
	case kWiimoteButton_Z: return "Z";

	// classic
	case kHighestWiimote + kClassicButton_A: return "A";
	case kHighestWiimote + kClassicButton_B: return "B";
	case kHighestWiimote + kClassicButton_Y: return "Y";
	case kHighestWiimote + kClassicButton_X: return "X";

	case kHighestWiimote + kClassicButton_Plus: return "+";
	case kHighestWiimote + kClassicButton_Minus: return "-";

	case kHighestWiimote + kClassicButton_Home: return "HOME";

	case kHighestWiimote + kClassicButton_Up: return "UP";
	case kHighestWiimote + kClassicButton_Down: return "DOWN";
	case kHighestWiimote + kClassicButton_Left: return "LEFT";
	case kHighestWiimote + kClassicButton_Right: return "RIGHT";

	case kHighestWiimote + kClassicButton_L: return "L";
	case kHighestWiimote + kClassicButton_R: return "R";

	case kHighestWiimote + kClassicButton_ZL: return "ZL";
	case kHighestWiimote + kClassicButton_ZR: return "ZR";
	}

	return base_type::get_button_name(button);
}

uint32 NativeWiimoteController::get_packet_delay()
{
	m_packet_delay = m_provider->get_packet_delay(m_index);
	return m_packet_delay;
}

void NativeWiimoteController::set_packet_delay(uint32 delay)
{
	m_packet_delay = delay;
	m_provider->set_packet_delay(m_index, delay);
}

ControllerState NativeWiimoteController::raw_state()
{
	ControllerState result{};
	if (!is_connected())
		return result;
	m_provider->set_packet_delay(m_index,m_packet_delay);

	const auto snapshot = m_provider->get_state_snapshot(m_index);
	const auto& state = *snapshot;
	for (int i = 0; i < std::numeric_limits<uint16>::digits; i++)
		result.buttons.SetButtonState(i, (state.buttons & (1 << i)) != 0);

	if (std::holds_alternative<NunchuckData>(state.m_extension))
	{
		const auto& nunchuck = std::get<NunchuckData>(state.m_extension);
		if (nunchuck.c)
			result.buttons.SetButtonState(kWiimoteButton_C, true);

		if (nunchuck.z)
			result.buttons.SetButtonState(kWiimoteButton_Z, true);

		result.axis = nunchuck.axis;
	}
	else if (std::holds_alternative<ClassicData>(state.m_extension))
	{
		const auto& classic = std::get<ClassicData>(state.m_extension);
		uint64 buttons = (uint64)classic.buttons << kHighestWiimote;
		for (int i = 0; i < std::numeric_limits<uint64>::digits; i++)
		{
			// OR with base buttons
			if((buttons & (1ULL << i)))
				result.buttons.SetButtonState(i, true);
		}
		result.axis = classic.left_axis;
		result.rotation = classic.right_axis;
		result.trigger = classic.trigger;
	}

	return result;
}
