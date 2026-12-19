'use strict';
let mode = 'demo', current = null, generation = 0, pending = false, toastTimer;
const $ = id => document.getElementById(id);
const set = (id, value) => { $(id).textContent = value; };
const isNum = v => typeof v === 'number' && Number.isFinite(v);
const kg = v => isNum(v) ? v.toFixed(2) + ' kg' : '—';
const days = v => isNum(v) ? (v === 0 ? 'Due now' : v.toFixed(1) + ' days') : '—';
const fmt = t => isNum(t) ? new Date(t*1000).toLocaleString([], {month:'short',day:'numeric',hour:'2-digit',minute:'2-digit'}) : '—';
const num = (v, n=2) => isNum(v)?v.toFixed(n):'—';
const esc = v => String(v ?? '').replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
function pill(id, text, style='') { const el=$(id); el.textContent=text; el.className='pill '+style; }
function metric(id,v,units,n=2){const el=$(id);el.replaceChildren(document.createTextNode(isNum(v)?v.toFixed(n):'—'));if(isNum(v)){const span=document.createElement('span');span.className='unit';span.textContent=units;el.append(span);}}
function severity(status=''){ if (/HIGH GAS|GAS WARNING|DEMO WARNING|URGENT|ERROR|FAILED/.test(status)) return 'bad';if (/LOW GAS|WARM|CALIBR|UNAVAILABLE|NO CYLINDER|REFILL|ZERO RESPONSE/.test(status))return 'warn';if (/MONITORING|sent/i.test(status))return 'good';return ''; }
function alertBox(style,title,detail){$('alert').className='alert '+style;set('alert-mark',style==='bad'||style==='warn'?'!':style==='good'?'✓':'i');set('alert-title',title);set('alert-message',detail);}
function toast(message,ok=true){const el=$('toast');el.textContent=message;el.className='toast'+(ok?'':' bad');el.hidden=false;clearTimeout(toastTimer);toastTimer=setTimeout(()=>{el.hidden=true;},5500);}
function render(s){
  current=s;const r=s.reading || {}, valid=!!s.reading&&!s.stale, demo=s.mode==='demo', p=s.prediction;
  set('source-note', demo?'Simulated readings for a project demonstration.':'Live ESP32 data from your Firebase Realtime Database.');
  pill('source-badge',demo?'Demo data':s.stale?'Live data unavailable or stale':'Live data',demo?'info':s.stale?'warn':'good');
  $('export').href='/api/export?mode='+s.mode;$('export-table').href=$('export').href;
  $('demo-controls').hidden=!demo;
  document.querySelectorAll('[data-scenario]').forEach(b=>b.classList.toggle('active',b.dataset.scenario===s.demo_scenario));
  const status=r.status || 'WAITING FOR DATA', sev=severity(status);
  if (!demo&&s.stale) alertBox('warn','Live readings unavailable or out of date',s.firebase.detail+' Last known values are withheld.');
  else if (r.gas_warning || r.demo_test) alertBox('bad',demo?'Simulated high gas response':r.demo_test?'Device test warning':'High MQ-2 response',demo||r.demo_test?'Demonstration alert only. No physical leakage is being measured by this test.':'High raw sensor response; not a confirmed gas concentration. Use certified equipment for safety.');
  else if (!r.hx711_ready) alertBox('bad',demo?'Simulated HX711 fault':'HX711 error — weight unavailable','The load-cell data is invalid. No refill estimate will be generated.');
  else if (r.refill_urgent) alertBox('bad',demo?'Simulated urgent refill':'Refill urgent','Estimated gas remaining is at or below 10%.');
  else if (r.low_gas) alertBox('warn',demo?'Simulated low gas alert':'Refill required','Estimated gas remaining is at or below 20%.');
  else if (sev==='warn') alertBox('warn',status,'Check sensor readiness or calibration before relying on weight data.');
  else alertBox(demo?'info':'good',demo?'Demo monitoring active':'Monitoring active',demo?'Synthetic values update every five seconds. Select a scenario to demonstrate warnings.':'Current sensor readings received. No configured warning threshold crossed.');
  set('last-reading',s.reading?'Updated '+fmt(r.ts):'No measurement');
  metric('gross',valid?r.weight_kg:null,'kg');metric('remaining',valid?r.remaining_gas_kg:null,'kg');metric('used',valid?r.consumed_gas_kg:null,'kg');metric('mq',valid?r.mq2_adc:null,'ADC',0);
  set('gross-detail',valid&&r.weight_valid?'HX711 reading valid':valid?'Weight unavailable':'Awaiting fresh data');
  set('remaining-detail',valid&&r.weight_valid&&r.cylinder_present?'Calculated from cylinder weight':'No valid gas weight');
  set('mq-detail',valid?(r.mq2_ready?(r.mq2_adc===0?'Zero ADC · check wiring':'Raw ADC · not ppm'):'Warming up / unavailable'):'Awaiting fresh data');
  const percentage=valid&&isNum(r.gas_percentage)?Math.min(100,Math.max(0,r.gas_percentage)):null;
  const fillColor=percentage===null?'#e2e9e5':percentage<=10?'#e68b90':percentage<=20?'#f5c578':'#83cfb0';
  const barColor=percentage!==null&&percentage<=10?'#b62d38':percentage!==null&&percentage<=20?'#b87118':'#147b63';
  $('tank-fill').style.height=(percentage??0)+'%';$('tank-fill').style.background=fillColor;
  $('progress-fill').style.width=(percentage??0)+'%';$('progress-fill').style.background=barColor;
  set('tank-number',percentage===null?'—':percentage.toFixed(0)+'%');set('cylinder-remaining',valid?kg(r.remaining_gas_kg):'—');
  pill('weight-badge',!valid?'Unavailable':percentage===null?'No valid weight':percentage<=10?'Urgent':percentage<=20?'Low gas':'Available',!valid||percentage===null?'warn':percentage<=10?'bad':percentage<=20?'warn':'good');
  set('capacity',kg(s.capacity_kg));set('empty',kg(s.empty_kg));
  set('refill-days',days(p.days_to_refill));set('empty-days',days(p.days_to_empty));set('rate',isNum(p.rate_kg_day)?p.rate_kg_day.toFixed(3)+' kg/day':'—');
  set('samples',p.samples);set('fit',isNum(p.r2)?p.r2.toFixed(3):'—');
  set('refill-date',isNum(p.days_to_refill)?p.days_to_refill===0?'Refill threshold reached':'Estimated '+new Date(Date.now()+p.days_to_refill*86400000).toLocaleDateString([], {month:'short',day:'numeric',year:'numeric'}):'Insufficient valid data');
  pill('model-badge',demo?'Synthetic dataset':'Live history','purple');
  set('model-note',p.source+'. '+p.note);
  pill('firebase-pill',s.firebase.connection,s.firebase.connection==='connected'?'good':s.firebase.connection==='not configured'?'warn':'');
  set('firebase-detail',s.firebase.detail);
  pill('hx-pill',!valid?'Unavailable':r.hx711_ready?'Connected':'Error',!valid?'warn':r.hx711_ready?'good':'bad');
  set('hx-detail',!valid?'Waiting for fresh data':r.calibrated?'Calibrated':'Calibration not available');
  pill('mq-pill',!valid?'Unavailable':r.gas_warning?'High':r.mq2_ready?(r.mq2_adc===0?'Check wiring':'Warmup done'):'Not ready',!valid?'warn':r.gas_warning?'bad':r.mq2_ready&&r.mq2_adc!==0?'good':'warn');
  pill('telegram-pill',s.telegram_configured?'Configured':'Setup needed',s.telegram_configured?'good':'warn');
  set('telegram-hint',s.telegram_configured?'Manually requested test, explicitly labeled as a simulation.':'Enter bot token and chat ID in config.json, then restart.');
  set('storage-detail',s.reading_count+' stored '+s.mode+' readings · SQLite'+(!demo&&s.firebase.history_detail?' · '+s.firebase.history_detail:''));
  drawChart(s.history,s.capacity_kg);
  const tbody=$('history-body');tbody.innerHTML=s.history.length?s.history.slice(-10).reverse().map(v=>'<tr><td>'+esc(fmt(v.ts))+'</td><td>'+num(v.weight_kg)+'</td><td>'+num(v.remaining_gas_kg)+'</td><td>'+num(v.mq2_adc,0)+'</td><td><span class="status-text '+severity(v.status)+'">'+esc(v.status)+'</span></td></tr>').join(''):'<tr><td colspan="5" class="empty-state">No stored readings yet.</td></tr>';
  $('events').innerHTML=s.events.length?s.events.slice(0,12).map(e=>'<div class="event"><span class="event-icon '+severity(e.title)+'">'+(severity(e.title)==='bad'?'!':'•')+'</span><div><div class="event-title">'+esc(e.title)+'</div><div class="event-detail">'+esc(e.detail)+'</div><div class="event-time">'+esc(fmt(e.ts))+(e.simulated?' · Test / demo':'')+'</div></div></div>').join(''):'<div class="empty-state">No alerts recorded yet.</div>';
}
function drawChart(rows,capacity) {
  const canvas=$('trend-chart'),rect=canvas.getBoundingClientRect(),dpr=window.devicePixelRatio||1;
  canvas.width=Math.max(1,Math.round(rect.width*dpr));canvas.height=Math.max(1,Math.round(rect.height*dpr));
  const ctx=canvas.getContext('2d');ctx.setTransform(dpr,0,0,dpr,0,0);const w=rect.width,h=rect.height;
  ctx.clearRect(0,0,w,h);
  const points=rows.filter(v=>isNum(v.ts)&&isNum(v.remaining_gas_kg));
  $('chart-empty').hidden=points.length>0;if(!points.length)return;
  const pad={l:42,r:15,t:14,b:31},pw=w-pad.l-pad.r,ph=h-pad.t-pad.b;
  if(pw<20||ph<20)return;
  const start=Math.min(...rows.map(v=>v.ts)),end=Math.max(...rows.map(v=>v.ts)),span=Math.max(1,end-start);
  const ymax=Math.max(capacity,...points.map(v=>v.remaining_gas_kg),1);
  const x=v=>pad.l+((v.ts-start)/span)*pw,y=v=>pad.t+ph-(v.remaining_gas_kg/ymax)*ph;
  ctx.font='11px Segoe UI, Arial';ctx.fillStyle='#677c76';ctx.textAlign='right';ctx.textBaseline='middle';
  for(let i=0;i<=4;i++){let yy=pad.t+ph-i/4*ph;ctx.strokeStyle='#e8eeeb';ctx.beginPath();ctx.moveTo(pad.l,yy);ctx.lineTo(w-pad.r,yy);ctx.stroke();ctx.fillText((ymax*i/4).toFixed(1),pad.l-7,yy);}
  ctx.textBaseline='top';ctx.textAlign='center';
  const ticks=w<380?3:5;
  for(let i=0;i<ticks;i++){let t=start+span*i/(ticks-1);let label=span>86400?new Date(t*1000).toLocaleDateString([], {month:'short',day:'numeric'}):new Date(t*1000).toLocaleTimeString([], {hour:'2-digit',minute:'2-digit'});ctx.textAlign=i===0?'left':i===ticks-1?'right':'center';ctx.fillText(label,pad.l+pw*i/(ticks-1),pad.t+ph+9);}
  ctx.strokeStyle='#147b63';ctx.lineWidth=2.5;ctx.lineJoin='round';ctx.lineCap='round';ctx.beginPath();let previous=false;
  for(const v of rows){if(!isNum(v.remaining_gas_kg)){previous=false;continue;}if(previous)ctx.lineTo(x(v),y(v));else ctx.moveTo(x(v),y(v));previous=true;}ctx.stroke();
  ctx.fillStyle='#147b63';for(const v of points){ctx.beginPath();ctx.arc(x(v),y(v),2.7,0,2*Math.PI);ctx.fill();}
}
async function refresh(){if(pending)return;const g=generation,m=mode;pending=true;try{const response=await fetch('/api/state?mode='+m,{cache:'no-store'});if(!response.ok)throw Error('Server data unavailable');const s=await response.json();if(g===generation)render(s);}catch(e){if(g===generation)alertBox('warn','Dashboard connection error','Check that app.py is running.');}finally{pending=false;if(g!==generation)refresh();}}
function chooseMode(m){if(m===mode)return;mode=m;generation++;$('mode-demo').classList.toggle('active',m==='demo');$('mode-live').classList.toggle('active',m==='live');$('mode-demo').setAttribute('aria-pressed',String(m==='demo'));$('mode-live').setAttribute('aria-pressed',String(m==='live'));$('demo-controls').hidden=m==='live';current=null;alertBox('info','Loading '+m+' readings','Switching data source.');const empty={mode:m,reading:null,stale:true,history:[],events:[],reading_count:0,prediction:{samples:0,source:'Loading',note:'Please wait'},firebase:{connection:'connecting',detail:'Retrieving status'},telegram_configured:false,device_id:'',capacity_kg:5,empty_kg:2};render(empty);refresh();}
$('mode-demo').addEventListener('click',()=>chooseMode('demo'));$('mode-live').addEventListener('click',()=>chooseMode('live'));
document.querySelectorAll('[data-scenario]').forEach(b=>b.addEventListener('click',async()=>{
  if(mode!=='demo')return;const g=++generation; b.disabled=true;
  try{const res=await fetch('/api/demo',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({scenario:b.dataset.scenario})});if(!res.ok)throw Error();const s=await res.json();if(g===generation&&mode==='demo')render(s);}catch(e){toast('Could not set demo scenario.',false);}finally{b.disabled=false;}
}));
$('telegram-button').addEventListener('click',async()=>{const b=$('telegram-button');b.disabled=true;b.textContent='Sending test…';try{const res=await fetch('/api/telegram',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({mode})});const result=await res.json();toast(result.message,result.ok===true);refresh();}catch(e){toast('Could not reach the local dashboard server.',false);}finally{b.disabled=false;b.textContent='Send Telegram test';}});
let resizeTimer;window.addEventListener('resize',()=>{clearTimeout(resizeTimer);resizeTimer=setTimeout(()=>{if(current)drawChart(current.history,current.capacity_kg);},100);});
refresh();setInterval(refresh,5000);
