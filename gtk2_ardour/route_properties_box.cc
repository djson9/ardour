/*
 * Copyright (C) 2011-2017 Paul Davis <paul@linuxaudiosystems.com>
 * Copyright (C) 2024 Ben Loftis <ben@harrisonconsoles.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

#include <cassert>
#include <glibmm/miscutils.h>
#include <ytkmm/widget.h>

#include "pbd/compose.h"

#include "ardour/audio_track.h"
#include "ardour/plugin_insert.h"
#include "ardour/audio_rack.h"
#include "ardour/port_insert.h"
#include "ardour/route.h"
#include "ardour/amp.h"
#include "ardour/session.h"

#include "gtkmm2ext/gui_thread.h"
#include "gtkmm2ext/utils.h"

#include "widgets/tooltips.h"

#include "ardour_ui.h"
#include "audio_rack_ui.h"
#include "gain_meter.h"
#include "mixer_ui.h"
#include "plugin_selector.h"
#include "plugin_ui.h"
#include "port_insert_ui.h"
#include "route_properties_box.h"
#include "public_editor.h"
#include "time_axis_view.h"
#include "timers.h"
#include "ui_config.h"

#include "pbd/i18n.h"

using namespace Gtk;
using namespace ARDOUR;
using namespace ArdourWidgets;

class ProcessorUIFrame : public Gtk::Frame
{
public:
	ProcessorUIFrame (std::shared_ptr<Route>, std::shared_ptr<Processor>, GenericPluginUI*);

private:
	void save_state () const;

	Gtk::HBox    _top;
	Gtk::VBox    _ctrl_box;
	Gtk::Label   _label;
	ArdourButton _collapse_btn;
	ArdourButton _enable_btn;

	std::string                _strip_id;
	std::string                _state_id;
	GenericPluginUI*           _ui;
	std::shared_ptr<Processor> _proc;
	PBD::ScopedConnectionList  _connections;
};

ProcessorUIFrame::ProcessorUIFrame (std::shared_ptr<Route> r, std::shared_ptr<Processor> p, GenericPluginUI* ui)
	: _label (p->display_name ())
	, _collapse_btn (ArdourButton::default_elements, true)
	, _enable_btn (ArdourButton::just_led_default_elements)
	, _strip_id (string_compose ("strip %1", r->id ().to_s ()))
	, _state_id (string_compose ("procuiframe %1", p->id ().to_s ()))
	, _ui (ui)
	, _proc (p)
{
	_label.property_angle () = 90;
	_collapse_btn.set_icon (ArdourIcon::ArrowRight);
	_collapse_btn.set_name ("processor collapse button");
	_collapse_btn.set_tweaks (ArdourButton::Square);
	_enable_btn.set_tweaks (ArdourButton::ExpandtoSquare);

	ui->set_no_show_all ();

	_ctrl_box.pack_start (_collapse_btn, false, false, 4);
	_ctrl_box.pack_start (_label, true, true);
	_ctrl_box.pack_start (_enable_btn, false, false, 7);
	_top.pack_start (_ctrl_box, false, false);
	_top.pack_start (*ui, true, true);
	add (_top);
	show_all ();

	set_tooltip (&_collapse_btn, _("Collapse"));
	set_tooltip (&_enable_btn, _("Bypass"));

	_enable_btn.set_active (_proc->enabled ());
	_collapse_btn.signal_clicked.connect ([&] () {
			bool a = !_collapse_btn.get_active ();
			_ui->set_visible (a);
			save_state ();
			_collapse_btn.set_icon (a ? ArdourIcon::ArrowLeft : ArdourIcon::ArrowRight);
			});
	_enable_btn.signal_clicked.connect ([&] () { _proc->enable (!_proc->enabled ()); });

	p->ActiveChanged.connect (_connections, invalidator (*this), [&] () { _enable_btn.set_active (_proc->enabled ()); }, gui_context ());

	bool            visible = true;
	GUIObjectState& st      = *ARDOUR_UI::instance ()->gui_object_state;
	XMLNode*        strip   = st.get_or_add_node (_strip_id);
	XMLNode*        n       = GUIObjectState::get_node (strip, _state_id);
	if (n) {
		n->get_property (X_("visible"), visible);
	}
	_collapse_btn.set_active (!visible);
	_collapse_btn.set_icon (visible ? ArdourIcon::ArrowLeft : ArdourIcon::ArrowRight);
	_ui->set_visible (visible);
}

void
ProcessorUIFrame::save_state () const
{
	GUIObjectState& st    = *ARDOUR_UI::instance ()->gui_object_state;
	XMLNode*        strip = st.get_or_add_node (_strip_id);
	XMLNode*        state = st.get_or_add_node (strip, _state_id);
	state->set_property (X_("visible"), !_collapse_btn.get_active ());
}

/* ****************************************************************************/

RoutePropertiesBox::RoutePropertiesBox ()
	: _insert_box (nullptr)
	, _show_insert (false)
	, _idle_refill_processors_id (-1)
{
	set_data ("ardour-device-panel", this);
	_scroller.set_policy (Gtk::POLICY_AUTOMATIC, Gtk::POLICY_NEVER);
	_scroller.add (_box);

	/* the return of the ScrolledWindowViewport mess:
	 * remove shadow from scrollWindow's viewport
	 * see http://www.mail-archive.com/gtkmm-list@gnome.org/msg03509.html
	 */
	Gtk::Viewport* viewport = (Gtk::Viewport*) _scroller.get_child();
	viewport->set_shadow_type(Gtk::SHADOW_NONE);
	viewport->set_border_width(0);

	_box.set_spacing (4);
	_insert_frame.set_no_show_all ();

	pack_start (_insert_frame, false, false, 4);
	pack_start (_scroller, true, true);
	_empty_device_hint.set_text (_("Double-click the empty processor list to add a device"));
	_empty_device_hint.set_no_show_all ();
	pack_start (_empty_device_hint, true, true);
	show_all();

	ARDOUR_UI::instance()->ActionsReady.connect_same_thread (_forever_connections, std::bind (&RoutePropertiesBox::ui_actions_ready, this));
}

RoutePropertiesBox::~RoutePropertiesBox ()
{
	_focus_connection.disconnect ();
	drop_plugin_uis ();
}

void
RoutePropertiesBox::on_map ()
{
	Gtk::HBox::on_map ();
	_focus_connection.disconnect ();
	if (auto window = dynamic_cast<Gtk::Window*> (get_toplevel ())) {
		_focus_connection = window->signal_set_focus ().connect (sigc::mem_fun (*this, &RoutePropertiesBox::update_focus_highlight));
		update_focus_highlight (window->get_focus ());
	}
}

void
RoutePropertiesBox::on_unmap ()
{
	_focus_connection.disconnect ();
	update_focus_highlight (nullptr);
	Gtk::HBox::on_unmap ();
}

void
RoutePropertiesBox::update_focus_highlight (Gtk::Widget* focus)
{
	while (focus && focus != _insert_box) focus = focus->get_parent ();
	if (_insert_box) _insert_box->set_focus_highlight (focus == _insert_box);
}

void
RoutePropertiesBox::ui_actions_ready ()
{
	Glib::RefPtr<ToggleAction> tact = ActionManager::get_toggle_action (X_("Editor"), X_("show-editor-mixer"));
	tact->signal_toggled().connect (sigc::mem_fun (*this, &RoutePropertiesBox::update_processor_box_visibility));
}

void
RoutePropertiesBox::session_going_away ()
{
	ENSURE_GUI_THREAD (*this, &RoutePropertiesBox::session_going_away);
	SessionHandlePtr::session_going_away ();

	_insert_frame.remove ();
	drop_plugin_uis ();
	drop_route ();
	delete _insert_box;
	_insert_box = nullptr;
}

void
RoutePropertiesBox::set_session (ARDOUR::Session* s) {
	SessionHandlePtr::set_session (s);
	if (!s) {
		return;
	}
	delete _insert_box;
	_insert_box = new ProcessorBox (_session, std::bind (&Mixer_UI::plugin_selector, Mixer_UI::instance()), Mixer_UI::instance()->selection(), 0);
	_insert_box->show_all ();
	_insert_box->TrackFocusRequested.connect ([this] () {
		auto& editor = PublicEditor::instance ();
		auto* view = editor.time_axis_view_from_stripable (_route);
		if (!view || !view->marked_for_display ()) return false;
		editor.ensure_time_axis_view_is_visible (*view, false);
		view->focus_track_header ();
		return view->track_header_has_focus ();
	});
	_insert_box->ProcessorSelected.connect ([this] (std::shared_ptr<Processor> p) {
		if (Glib::getenv ("ARDOUR_LIVE_LAYOUT") == "1") {
			if (_selected_processor.lock () == p) return;
			_selected_processor = p;
			idle_refill_processors ();
			return;
		}
		for (auto ui : _rack_uis) if (ui->rack () == p) {
			int x, y;
			if (ui->translate_coordinates (_box, 0, 0, x, y)) _scroller.get_hadjustment ()->set_value (x);
		}
	});
	_insert_box->RackFocusRequested.connect ([this] (std::shared_ptr<Processor> p) {
		if (_idle_refill_processors_id < 0) {
			for (auto ui : _rack_uis) if (ui->rack () == p && ui->focus_chains ()) return;
		}
		// Selection may have queued the panel's first build in this event loop.
		_focus_rack = p;
		idle_refill_processors ();
	});

	float ui_scale = std::max<float> (1.f, UIConfiguration::instance().get_ui_scale());
	_insert_frame.remove ();
	_insert_frame.add (*_insert_box);
	_insert_frame.set_padding (4);
	_insert_frame.set_size_request (144 * ui_scale, (Glib::getenv ("ARDOUR_LIVE_LAYOUT") == "1" ? 160 : 236) * ui_scale);

	_session->SurroundMasterAddedOrRemoved.connect (_session_connections, invalidator (*this), std::bind (&RoutePropertiesBox::surround_master_added_or_removed, this), gui_context());
}

void
RoutePropertiesBox::surround_master_added_or_removed ()
{
	set_route (_route, true);
}

void
RoutePropertiesBox::set_route (std::shared_ptr<Route> r, bool force_update)
{
	if (r == _route && !force_update) {
		return;
	}

	if (!r) {
		drop_route ();
		return;
	}

	_selected_processor.reset ();
	_focus_rack.reset ();
	_route = r;
	_route_connections.drop_connections ();

	_route->processors_changed.connect (_route_connections, invalidator (*this), std::bind (&RoutePropertiesBox::idle_refill_processors, this), gui_context());
	_route->PropertyChanged.connect (_route_connections, invalidator (*this), std::bind (&RoutePropertiesBox::property_changed, this, _1), gui_context ());
	_route->DropReferences.connect (_route_connections, invalidator (*this), std::bind (&RoutePropertiesBox::drop_route, this), gui_context());

	std::shared_ptr<AudioTrack> at = std::dynamic_pointer_cast<AudioTrack>(_route);
	if (at) {
		at->FreezeChange.connect (_route_connections, invalidator (*this), std::bind (&RoutePropertiesBox::map_frozen, this), gui_context());
	}

	_insert_box->set_route (r);
	if (Glib::getenv ("ARDOUR_LIVE_LAYOUT") == "1") idle_refill_processors ();
	else refill_processors ();
}

bool
RoutePropertiesBox::choose_new_plugin (std::shared_ptr<Route> route)
{
	if (!route || route != _route || !_insert_box) return false;
	_insert_box->choose_new_plugin ();
	return true;
}

bool
RoutePropertiesBox::focus_processors ()
{
	if (!_route || !_insert_box) return false;
	update_processor_box_visibility ();
	return _insert_box->focus_processors ();
}

void
RoutePropertiesBox::map_frozen ()
{
	ENSURE_GUI_THREAD (*this, &RoutePropertiesBox::map_frozen)
		std::shared_ptr<AudioTrack> at = std::dynamic_pointer_cast<AudioTrack>(_route);
	if (at && _insert_box) {
		switch (at->freeze_state()) {
			case AudioTrack::Frozen:
				_insert_box->set_sensitive (false);
				break;
			default:
				_insert_box->set_sensitive (true);
				break;
		}
	}
}

void
RoutePropertiesBox::update_processor_box_visibility ()
{
	const bool live_layout = Glib::getenv ("ARDOUR_LIVE_LAYOUT") == "1";
	_empty_device_hint.set_text (_has_devices ? _("Select a plugin or rack to view its controls") : _("Double-click the empty processor list to add a device"));
	_empty_device_hint.set_visible (live_layout && _proc_uis.empty () && _rack_uis.empty () && !_fader_ui);
	_show_insert = !ActionManager::get_toggle_action (X_("Editor"), X_("show-editor-mixer"))->get_active ();
	/* In the compact layout the processor list is also the entry point for
	 * adding the first device to an empty track. */
	if (!_show_insert || ((_proc_uis.empty () && _rack_uis.empty ()) && Glib::getenv ("ARDOUR_LIVE_LAYOUT") != "1")) {
		_insert_frame.hide ();
	} else {
		_insert_frame.show ();
	}

#ifndef MIXBUS
	if (_show_insert || !(_proc_uis.empty () && _rack_uis.empty ())) {
		float ui_scale = std::max<float> (1.f, UIConfiguration::instance().get_ui_scale());
		int height = (live_layout ? 180 : 365) * ui_scale;
		if (live_layout && (!_rack_uis.empty () || _fader_ui)) {
			int width, content_height;
			_box.get_size_request (width, content_height);
			// Neighboring plugin cards can be taller than the rack. The device
			// scroller has no vertical scrollbar, so reserve their full height.
			height = std::max<int> ((_fader_ui ? 180 : 270) * ui_scale, content_height + 12 * ui_scale);
		}
		set_size_request (-1, height);
	} else {
		set_size_request (-1, -1);
	}
#endif
}

void
RoutePropertiesBox::property_changed (const PBD::PropertyChange& what_changed)
{
}

void
RoutePropertiesBox::drop_route ()
{
	drop_plugin_uis ();
	_insert_frame.hide ();
	_selected_processor.reset ();
	_has_devices = false;
	_route.reset ();
	_route_connections.drop_connections ();
	if (_idle_refill_processors_id >= 0) {
		g_source_destroy (g_main_context_find_source_by_id (NULL, _idle_refill_processors_id));
		_idle_refill_processors_id = -1;
	}
}

void
RoutePropertiesBox::drop_plugin_uis ()
{
	_fader_update.disconnect ();
	std::list<Gtk::Widget*> children = _box.get_children ();
	for (auto const& child : children) {
		child->hide ();
		_box.remove (*child);
		delete child;
	}

	for (auto const& ui : _proc_uis) {
		ui->stop_updating (0);
		delete ui;
	}

	_processor_connections.drop_connections ();
	_proc_uis.clear ();
	for (auto ui : _rack_uis) delete ui;
	_rack_uis.clear ();
	delete _fader_ui;
	_fader_ui = nullptr;
}

void
RoutePropertiesBox::add_processor_to_display (std::weak_ptr<Processor> w)
{
	std::shared_ptr<Processor> p = w.lock ();
	if (Glib::getenv ("ARDOUR_LIVE_LAYOUT") == "1" && p == _route->amp ()) {
		_fader_ui = new GainMeter (_session, 100);
		_fader_ui->set_controls (_route, _route->peak_meter (), _route->amp (), _route->gain_control ());
		_fader_ui->set_width (Wide, 100);
		_fader_ui->setup_meters (100);
		auto frame = new Gtk::Frame (_("Fader"));
		frame->add (*_fader_ui);
		_box.pack_start (*frame, false, false);
		frame->show_all ();
		_fader_update = Timers::super_rapid_connect ([this] () {
			if (_fader_ui && _fader_ui->get_mapped ()) {
				_fader_ui->update_meters ();
				_fader_ui->effective_gain_display ();
			}
		});
		return;
	}
	if (auto rack = std::dynamic_pointer_cast<AudioRack> (p)) {
		auto ui = new AudioRackUI (rack, Mixer_UI::instance()->selection()); _rack_uis.push_back (ui);
		ui->ParentFocusRequested.connect ([this] () { return _insert_box && _insert_box->focus_processors (); });
		auto frame = new Gtk::Frame (rack->name ()); frame->add (*ui);
		_box.pack_start (*frame, false, false); frame->show_all (); return;
	}
	std::shared_ptr<PlugInsertBase> pib = std::dynamic_pointer_cast<PlugInsertBase> (p);
	if (!pib) {
		return;
	}
#ifdef MIXBUS
	if (std::dynamic_pointer_cast<PluginInsert> (pib)->channelstrip () != Processor::None) {
		return;
	}
#endif
	GenericPluginUI* plugin_ui = new GenericPluginUI (pib, true, true, Glib::getenv ("ARDOUR_LIVE_LAYOUT") == "1" ? 16 : 0);
	plugin_ui->FullControlsRequested.connect ([this, p] () { _insert_box->generic_edit_processor (p); });
	if (plugin_ui->empty ()) {
		delete plugin_ui;
		return;
	}
	//pib->DropReferences.connect (_processor_connections, invalidator (*this), std::bind (&RoutePropertiesBox::refill_processors, this), gui_context());
	_proc_uis.push_back (plugin_ui);
#if 0
	ArdourWidgets::Frame* frame = new ArdourWidgets::Frame ();
	frame->set_label (p->display_name ());
	frame->add (*plugin_ui);
	frame->set_padding (0);
	_box.pack_start (*frame, false, false);
	plugin_ui->show ();
#else
	ProcessorUIFrame* frame = new ProcessorUIFrame (_route, p, plugin_ui);
	_box.pack_start (*frame, false, false);
#endif
}

int
RoutePropertiesBox::_idle_refill_processors (gpointer arg)
{
	static_cast<RoutePropertiesBox*>(arg)->refill_processors ();
	return 0;
}

void
RoutePropertiesBox::idle_refill_processors ()
{
	if (_idle_refill_processors_id < 0) {
		_idle_refill_processors_id = g_idle_add_full (G_PRIORITY_HIGH_IDLE + 10, _idle_refill_processors, this, NULL);
	}
}

void
RoutePropertiesBox::refill_processors ()
{
	if (!_session || _session->deletion_in_progress()) {
		return;
	}
	drop_plugin_uis ();

	assert (_route);

	if (!_route) {
		_idle_refill_processors_id = -1;
		return;
	}

	if (Glib::getenv ("ARDOUR_LIVE_LAYOUT") == "1") {
		auto selected = _selected_processor.lock ();
		_has_devices = false;
		_route->foreach_processor ([this, selected] (std::weak_ptr<Processor> weak) {
			auto p = weak.lock ();
			_has_devices |= bool (std::dynamic_pointer_cast<PlugInsertBase> (p) || std::dynamic_pointer_cast<AudioRack> (p));
			if (p && p == selected) add_processor_to_display (p);
		});
	} else {
		_route->foreach_processor (sigc::mem_fun (*this, &RoutePropertiesBox::add_processor_to_display));
	}
	if (_proc_uis.empty () && _rack_uis.empty () && !_fader_ui) {
		_scroller.hide ();
	} else {
		float ui_scale = std::max<float> (1.f, UIConfiguration::instance().get_ui_scale());
		int h = (_rack_uis.empty () ? 100 : 250) * ui_scale;
		if (_fader_ui) h = std::max<int> (h, _fader_ui->size_request ().height + 34 * ui_scale);
		for (auto const& ui : _proc_uis) {
			h = std::max<int> (h, ui->get_preferred_height () + /* frame label */ 34 * ui_scale);
		}
		h = std::min<int> (h, 300 * ui_scale);
		if (Glib::getenv ("ARDOUR_LIVE_LAYOUT") == "1" && _rack_uis.empty () && !_fader_ui) {
			/* The compact panel has a fixed height and no vertical scrollbar: keep a
			 * plugin card inside it so its own parameter list scrolls instead of
			 * running off the bottom of the window. */
			h = std::min<int> (h, 176 * ui_scale);
		}
		_box.set_size_request (-1, h);
		_scroller.show_all ();
	}
	update_processor_box_visibility ();
	_idle_refill_processors_id = -1;
	if (auto rack = _focus_rack.lock ()) {
		_focus_rack.reset ();
		if (rack == _selected_processor.lock ()) for (auto ui : _rack_uis) if (ui->rack () == rack) ui->focus_chains ();
	}
}
