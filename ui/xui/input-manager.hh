#pragma once
#include "common.hh"

class InputManager
{
protected:
	ImVec2 m_last_mouse_pos;
	bool m_navigating_with_controller;
	uint32_t m_buttons;
    uint32_t m_previous_dpad = 0;
	bool m_mouse_moved;

public:
	InputManager();
	void Update();
    void SyncMouseAfterOpening() {
        m_last_mouse_pos = ImGui::GetMousePos();
        m_mouse_moved = false;
    }
	inline bool IsNavigatingWithController() { return m_navigating_with_controller; }
	inline bool MouseMoved() { return m_mouse_moved; }
	inline uint32_t CombinedButtons() { return m_buttons; }
};

extern InputManager g_input_mgr;
