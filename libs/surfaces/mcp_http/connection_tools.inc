/* SPDX-License-Identifier: GPL-2.0-or-later
 * Included inside the server's anonymous namespace. All calls run on the main
 * event loop, never on the HTTP or audio thread. */
static std::string
handle_connection_tool (ARDOUR::Session& session, const pt::ptree& root,
                        const std::string& id, const std::string& tool)
{
    using namespace ARDOUR;
    auto& engine = session.engine();
    auto result = [&id](const std::string& body) {
        return jsonrpc_result(id, "{\"content\":[{\"type\":\"text\",\"text\":\"Connection state\"}],\"structuredContent\":" + body + "}");
    };
    if(tool=="control_surfaces/list"||tool=="control_surfaces/set_active"||tool=="control_surfaces/set_auto_enable") {
        auto& manager=ControlProtocolManager::instance();
        if(tool=="control_surfaces/set_auto_enable") {
            const auto value=get_optional_std<bool>(root,"params.arguments.enabled");
            if(!value)return jsonrpc_error(id,-32602,"Provide enabled boolean");
            Config->set_auto_enable_surfaces(*value);
            if(Config->save_state()!=0)return jsonrpc_error(id,-32000,"Could not save automatic surface preference");
        }
        if(tool=="control_surfaces/set_active") {
            const auto name=root.get<std::string>("params.arguments.name","");
            const auto value=get_optional_std<bool>(root,"params.arguments.active");
            if(!value||name=="MCP HTTP Server (Experimental)")return jsonrpc_error(id,-32602,"Provide active boolean for a surface other than this MCP server");
            ControlProtocolInfo* found=nullptr;
            for(auto* info:manager.control_protocol_infos())if(info->name==name)found=info;
            if(!found)return jsonrpc_error(id,-32602,"Control surface not found");
            const auto config=root.get<std::string>("params.arguments.config",found->config);
            if(found->active()!=*value) {
                const int rc=*value?manager.activate(*found,config):manager.deactivate(*found);
                if(rc!=0||found->active()!=*value)return jsonrpc_error(id,-32000,"Control surface did not reach requested state");
            }
            session.set_dirty();
        }
        std::ostringstream out;out<<"{\"autoEnable\":"<<(Config->get_auto_enable_surfaces()?"true":"false")<<",\"surfaces\":[";bool first=true;
        for(auto* info:manager.control_protocol_infos()) {
            if(!first)out<<',';first=false;
            out<<"{\"name\":\""<<json_escape(info->name)<<"\",\"active\":"<<(info->active()?"true":"false")<<",\"automatic\":"<<(info->automatic?"true":"false")<<"}";
        }
        out<<"]}";return result(out.str());
    }
    auto port_json = [&engine](const std::string& name) {
        std::ostringstream out;
        const auto handle = engine.port_engine().get_port_by_name(name);
        if (!handle) return std::string("null");
        const auto flags = engine.port_engine().get_port_flags(handle);
        out << "{\"name\":\"" << json_escape(name) << "\",\"type\":\""
            << (engine.port_engine().port_data_type(handle)==DataType::MIDI ? "midi" : "audio")
            << "\",\"direction\":\"" << ((flags & IsOutput) ? "output" : "input")
            << "\",\"physical\":" << ((flags & IsPhysical) ? "true" : "false") << ",\"connections\":[";
        std::vector<std::string> connections; engine.get_connections(name,connections);
        for (size_t i=0;i<connections.size();++i) { if(i)out<<',';out<<'"'<<json_escape(connections[i])<<'"'; }
        out << "]}"; return out.str();
    };
    if (tool=="routing/list_ports") {
        std::ostringstream out; out<<"{\"ports\":["; bool first=true;
        for (auto type : {DataType::AUDIO,DataType::MIDI}) {
            std::vector<std::string> names; engine.get_ports("",type,PortFlags(0),names);
            for (const auto& name:names) {if(!first)out<<',';first=false;out<<port_json(name);}
        }
        out<<"]}";return result(out.str());
    }
    if (tool=="routing/set_connection") {
        const auto source=root.get<std::string>("params.arguments.source","");
        const auto destination=root.get<std::string>("params.arguments.destination","");
        const auto connected=get_optional_std<bool>(root,"params.arguments.connected");
        auto& backend=engine.port_engine();
        const auto a=backend.get_port_by_name(source), b=backend.get_port_by_name(destination);
        if(!a||!b||!connected)return jsonrpc_error(id,-32602,"Provide two existing ports and connected boolean");
        if(!(backend.get_port_flags(a)&IsOutput)||!(backend.get_port_flags(b)&IsInput)||backend.port_data_type(a)!=backend.port_data_type(b))
            return jsonrpc_error(id,-32602,"Expected matching audio/MIDI output and input ports");
        if(!engine.port_is_mine(source)&&!engine.port_is_mine(destination))return jsonrpc_error(id,-32602,"At least one port must belong to this Ardour session");
        std::vector<std::string> connections;engine.get_connections(source,connections);
        const bool exists=std::find(connections.begin(),connections.end(),destination)!=connections.end();
        if(exists!=*connected) {
            const int rc=*connected?engine.connect(source,destination):engine.disconnect(source,destination);
            if(rc!=0)return jsonrpc_error(id,-32000,"Backend rejected port connection change");
            session.set_dirty();
        }
        return result("{\"source\":"+port_json(source)+",\"destination\":"+port_json(destination)+"}");
    }
    if(tool=="engine/set_buffer_size") {
        const int frames=root.get<int>("params.arguments.frames",0);
        if(frames<32||frames>8192||!session.transport_stopped())return jsonrpc_error(id,-32602,"Stop transport and provide frames between 32 and 8192");
        if(engine.set_buffer_size(frames)!=0)return jsonrpc_error(id,-32000,"Backend rejected buffer size");
        return result("{\"submitted\":true,\"requestedFrames\":"+std::to_string(frames)+",\"bufferFrames\":"+std::to_string(engine.samples_per_cycle())+"}");
    }
    if(tool=="engine/get_audio_setup"||tool=="engine/set_audio_device") {
        auto backend=engine.current_backend();
        if(!backend)return jsonrpc_error(id,-32000,"No audio backend loaded");
        const bool separate=backend->use_separate_input_and_output_devices();
        const auto inputs=separate?backend->enumerate_input_devices():backend->enumerate_devices();
        const auto outputs=separate?backend->enumerate_output_devices():backend->enumerate_devices();
        auto known=[](const std::vector<AudioBackend::DeviceStatus>& list,const std::string& name){
            for(auto const& d:list)if(d.name==name)return true;
            return false;
        };
        std::string warning;
        if(tool=="engine/set_audio_device") {
            const auto device=root.get<std::string>("params.arguments.device","");
            const auto input=root.get<std::string>("params.arguments.inputDevice",device);
            const auto output=root.get<std::string>("params.arguments.outputDevice",device);
            const int rate=root.get<int>("params.arguments.sampleRate",0);
            const int frames=root.get<int>("params.arguments.bufferFrames",0);
            if(input.empty()&&output.empty())return jsonrpc_error(id,-32602,"Provide device, or inputDevice and/or outputDevice");
            if(!session.transport_stopped())return jsonrpc_error(id,-32602,"Stop transport before changing the audio device");
            if(!output.empty()&&!known(outputs,output))return jsonrpc_error(id,-32602,"Unknown output device: "+output+" (see engine_get_audio_setup)");
            if(!input.empty()&&!known(inputs,input))return jsonrpc_error(id,-32602,"Unknown input device: "+input+" (see engine_get_audio_setup)");
            if(frames!=0&&(frames<32||frames>8192))return jsonrpc_error(id,-32602,"bufferFrames must be between 32 and 8192");
            if(engine.running()&&engine.stop()!=0)return jsonrpc_error(id,-32000,"Could not stop the audio engine");
            int rc=0;
            if(separate) {
                if(!input.empty())rc|=backend->set_input_device_name(input);
                if(!output.empty())rc|=backend->set_output_device_name(output);
            } else rc|=backend->set_device_name(output.empty()?input:output);
            if(rate>0)rc|=backend->set_sample_rate(rate);
            if(frames>0)rc|=backend->set_buffer_size(frames);
            if(rc!=0)warning="Backend rejected part of the device configuration";
            if(engine.start()!=0)return jsonrpc_error(id,-32000,"Audio engine failed to restart; "+(warning.empty()?std::string("check the device"):warning));
        }
        auto list=[](const std::vector<AudioBackend::DeviceStatus>& v){
            std::ostringstream o;o<<'[';bool first=true;
            for(auto const& d:v){if(!first)o<<',';first=false;o<<"{\"name\":\""<<json_escape(d.name)<<"\",\"available\":"<<(d.available?"true":"false")<<'}';}
            o<<']';return o.str();
        };
        std::ostringstream out;
        out<<"{\"backend\":\""<<json_escape(backend->name())<<"\",\"running\":"<<(engine.running()?"true":"false")
           <<",\"separateInputOutput\":"<<(separate?"true":"false")
           <<",\"device\":\""<<json_escape(backend->device_name())<<"\""
           <<",\"inputDevice\":\""<<json_escape(backend->input_device_name())<<"\""
           <<",\"outputDevice\":\""<<json_escape(backend->output_device_name())<<"\""
           <<",\"sampleRate\":"<<backend->sample_rate()<<",\"bufferFrames\":"<<backend->buffer_size();
        if(!warning.empty())out<<",\"warning\":\""<<json_escape(warning)<<"\"";
        out<<",\"inputDevices\":"<<list(inputs)<<",\"outputDevices\":"<<list(outputs)<<'}';
        return result(out.str());
    }
    const auto route=route_by_mcp_id(session,root.get<std::string>("params.arguments.id",""));
    if(!route)return jsonrpc_error(id,-32602,"Route not found");
    if(tool=="plugin/set_editor_visible") {
        const int index=root.get<int>("params.arguments.pluginIndex",-1);
        const auto visible=get_optional_std<bool>(root,"params.arguments.visible");
        auto plugin=index>=0?route->nth_plugin(index):std::shared_ptr<Processor>();
        if(!plugin||!visible)return jsonrpc_error(id,-32602,"Provide existing pluginIndex and visible boolean");
        if(*visible)plugin->ShowUI();else plugin->HideUI();
        return result("{\"submitted\":true}");
    }
    if(tool=="track/set_monitoring") {
        const auto mode=root.get<std::string>("params.arguments.mode","");
        const int value=mode=="auto"?0:mode=="input"?1:mode=="disk"?2:mode=="cue"?3:-1;
        if(value<0||!std::dynamic_pointer_cast<Track>(route)||!route->monitoring_control())return jsonrpc_error(id,-32602,"Provide a track and monitoring mode: auto, input, disk or cue");
        route->monitoring_control()->set_value(value,PBD::Controllable::NoGroup);session.set_dirty();
    }
    std::ostringstream out;out<<"{\"id\":\""<<json_escape(route->id().to_s())<<"\",\"monitoring\":";
    if(route->monitoring_control())out<<int(route->monitoring_control()->monitoring_choice());else out<<"null";
    for(bool input:{true,false}) {
        out<<(input?",\"inputs\":[":",\"outputs\":[");bool first=true;
        auto ports=(input?route->input():route->output())->ports();
        for(auto p=ports->begin();p!=ports->end();++p){if(!first)out<<',';first=false;out<<port_json(engine.make_port_name_non_relative((*p)->name()));}
        out<<']';
    }
    out<<'}';return result(out.str());
}
