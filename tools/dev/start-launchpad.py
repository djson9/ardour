#!/usr/bin/env python3
"""Open Jay's Ardour fork and restore the Launchpad session through MCP."""
from pathlib import Path
import argparse,json,os,subprocess,time,urllib.request
parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--session-root',type=Path,required=True)
root=parser.parse_args().session_root.resolve()
session=root/'Launchpad Piano'
app=Path.home()/'Applications/Ardour9.app/Contents'
def rpc(tool_name,**arguments):
 data=json.dumps(dict(jsonrpc='2.0',id=1,method='tools/call',params=dict(name=tool_name,arguments=arguments))).encode()
 request=urllib.request.Request('http://127.0.0.1:4820/mcp',data,{'Content-Type':'application/json'})
 with urllib.request.urlopen(request,timeout=10) as response:r=json.load(response)
 if 'error' in r:raise RuntimeError(r['error'])
 r=r['result']
 if r.get('isError'):raise RuntimeError(r)
 return r.get('structuredContent',r)
if not subprocess.run(['pgrep','-x','Ardour9'],capture_output=True).stdout:
 env=os.environ.copy();env.update(ARDOUR_DATA_PATH=str(app/'Resources'),ARDOUR_CONFIG_PATH=str(app/'Resources'),ARDOUR_DLL_PATH=str(app/'lib'),GTK_PATH=str(app/'lib'),VAMP_PATH=str(app/'lib'))
 log=open(root/'setup/ardour-mcp.log','a')
 subprocess.Popen([str(app/'MacOS/Ardour9'),'-a','-n',str(session)],env=env,stdin=subprocess.DEVNULL,stdout=log,stderr=log,start_new_session=True)
info=None
for i in range(150):
 try:info=rpc('session_get_info');break
 except (OSError,ValueError):time.sleep(.4)
if not info:raise RuntimeError('Ardour MCP did not start. Close any startup dialog, then run this launcher again.')
if Path(info['sessionPath'])!=session:raise RuntimeError('Another Ardour project is open; open Launchpad Piano first. That project was left unchanged.')
if info['transport']['rolling']:raise RuntimeError('Stop playback before running hardware setup.')
native_active=next(s for s in rpc('control_surfaces_list')['surfaces'] if s['name']=='Novation Launchpad X')['active']
rpc('control_surfaces_set_auto_enable',enabled=False)
rpc('control_surfaces_set_active',name='Novation Launchpad X',active=False)
tracks={t['name']:t['id'] for t in rpc('tracks_list')['tracks']};source=tracks['Chord Pads'];target=tracks['Recorded Chords']
for tid in (source,target):rpc('track_set_monitoring',id=tid,mode='input')
source_io=rpc('track_get_io',id=source);target_io=rpc('track_get_io',id=target)
src=next(p['name'] for p in source_io['outputs'] if p['type']=='midi');dst=next(p['name'] for p in target_io['inputs'] if p['type']=='midi')
rpc('routing_set_connection',source=src,destination=dst,connected=True)
plugin=next(p for p in rpc('track_get_info',id=source)['plugins'] if p['name']=='Chord Grid MIDI')
params=rpc('plugin_get_description',id=source,pluginIndex=plugin['index'])['parameters'];param=next(p for p in params if p['label']=='Launchpad enabled')
if native_active:
 rpc('plugin_set_parameter',id=source,pluginIndex=plugin['index'],parameterIndex=param['index'],value=0);time.sleep(.15)
rpc('plugin_set_parameter',id=source,pluginIndex=plugin['index'],parameterIndex=param['index'],value=1)
rpc('engine_set_buffer_size',frames=256)
rpc('track_set_rec_enable',id=target,value=True)
rpc('plugin_set_editor_visible',id=source,pluginIndex=plugin['index'],visible=True)
rpc('session_save')
print('Ready: Custom (top row, second from right) toggles Piano / Patterns.')
print('In Piano: Capture MIDI (top-right) starts/finishes pattern recording.')
print('After finishing, tap an empty pad to assign. In Patterns, top-right is Swap.')
print('To capture your pad performance in Ardour, use Ardour Record + Play.')
