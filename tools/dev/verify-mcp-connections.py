#!/usr/bin/env python3
"""Validate live MCP connection tools without changing the session topology.
Run against a disposable/test session; requires its MIDI track ID.
"""
import argparse,json,urllib.request
p=argparse.ArgumentParser();p.add_argument('--endpoint',default='http://127.0.0.1:4820/mcp');p.add_argument('--track-id',required=True);p.add_argument('--check-launchpad',action='store_true');a=p.parse_args()
def rpc(method,**params):
 request=urllib.request.Request(a.endpoint,json.dumps(dict(jsonrpc='2.0',id=1,method=method,params=params)).encode(),{'Content-Type':'application/json'})
 with urllib.request.urlopen(request,timeout=15) as response:return json.load(response)
def call(tool_name,**args):
 r=rpc('tools/call',name=tool_name,arguments=args)
 if 'error' in r:raise RuntimeError(r['error'])
 assert not r['result'].get('isError'),r
 return r['result'].get('structuredContent',r['result'])
def rejected(tool_name,**args):
 try:call(tool_name,**args)
 except RuntimeError:return
 raise AssertionError('Invalid call accepted: '+tool_name)
names={t['name'] for t in rpc('tools/list')['result']['tools']}
assert {'routing_list_ports','routing_set_connection','track_get_io','track_set_monitoring','engine_set_buffer_size','control_surfaces_list','control_surfaces_set_active','control_surfaces_set_auto_enable','plugin_set_editor_visible'}<=names
before=call('routing_list_ports');ports=before['ports']
output=next(x for x in ports if x['type']=='midi' and x['direction']=='output' and x['connections'])
destination=output['connections'][0]
rejected('routing_set_connection',source='missing-port',destination=destination,connected=True)
rejected('routing_set_connection',source=destination,destination=output['name'],connected=True)
audio=next(x for x in ports if x['type']=='audio' and x['direction']=='input')
rejected('routing_set_connection',source=output['name'],destination=audio['name'],connected=True)
call('routing_set_connection',source=output['name'],destination=destination,connected=True)
assert before==call('routing/list_ports'),'Idempotent connection changed topology'
track=call('track_get_io',id=a.track_id)
rejected('track_set_monitoring',id=a.track_id,mode='invalid')
assert track==call('track/get_io',id=a.track_id)
rejected('engine_set_buffer_size',frames=0)
rejected('control_surfaces_set_active',name='MCP HTTP Server (Experimental)',active=False)
rejected('plugin_set_editor_visible',id=a.track_id,pluginIndex=100000,visible=True)
assert call('session_get_info')['sessionName']
print('PASS: schemas, aliases, routing validation/idempotence, monitoring validation, engine limits, MCP self-protection and plugin bounds')

if a.check_launchpad:
 plugin=next(p for p in call('track_get_info',id=a.track_id)['plugins'] if p['name']=='Chord Grid MIDI')
 params={p['label']:p for p in call('plugin_get_description',id=a.track_id,pluginIndex=plugin['index'])['parameters']}
 connected=params['Launchpad connected'];sent=params['Launchpad sent LED packets']
 assert connected['isOutput'] and connected['currentValue']==1,connected
 assert sent['isOutput'] and sent['currentValue']>0 and int(sent['displayValue'])>0,sent
 rejected('plugin_set_parameter',id=a.track_id,pluginIndex=plugin['index'],parameterIndex=connected['index'],value=0)
 print('PASS: live read-only plugin outputs, display values, and write protection')
