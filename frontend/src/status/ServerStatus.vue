<script setup lang="ts">
import {computed,onBeforeUnmount,onMounted,ref,shallowRef} from 'vue'
import {modes,poolNames,pools,reasons,subscribe,type Pool,type Snapshot,type State} from './statusApi'

const emit=defineEmits<{close:[]}>()
const dialog=ref<HTMLDialogElement>()
const state=ref<State>('连接中')
const history=shallowRef<Snapshot[]>([])
const status=computed(()=>history.value.at(-1))
const work=computed(()=>status.value?.work)
const traffic=computed(()=>status.value?.transfer)
const metric=ref<Pool|'cpu'>('cpu')
const picked=ref<string>()
const elapsed=(s:Snapshot)=>Number(s.uptimeMs)
const span=300000
let stream:AbortController|undefined
function record(s:Snapshot){
  const last=status.value
  if(last?.instance!==s.instance){history.value=[];picked.value=undefined}
  else if(BigInt(last.sequence)>=BigInt(s.sequence)||elapsed(last)>elapsed(s))return
  history.value=[...history.value.filter(x=>elapsed(s)-elapsed(x)<=span).slice(-149),s]
}
function reconnect(){
  stream?.abort()
  if(document.hidden){state.value='已暂停';return}
  state.value='连接中'
  stream=new AbortController()
  subscribe(stream.signal,record,s=>{
    state.value=s
    if(s==='无访问权限'||s==='此版本不支持')history.value=[]
  })
}
onMounted(()=>{
  dialog.value?.showModal()
  document.addEventListener('visibilitychange',reconnect)
  reconnect()
})
onBeforeUnmount(()=>{
  document.removeEventListener('visibilitychange',reconnect)
  stream?.abort()
  dialog.value?.close()
})
function save(){
  const link=document.createElement('a')
  link.href=URL.createObjectURL(new Blob([JSON.stringify(status.value,null,2)+'\n'],{type:'application/json'}))
  link.download='netdisk-status.json'
  link.click()
  setTimeout(()=>URL.revokeObjectURL(link.href),1000)
}
function duration(ms:number){
  const s=Math.floor(ms/1000)
  return [Math.floor(s/3600),Math.floor(s/60)%60,s%60].map(n=>String(n).padStart(2,'0')).join(':')
}
function cpu(v:number|null){return v===null?'暂无样本':(v/100).toFixed(2)+'%'}
function ms(ns:string){return (Number(ns)/1e6).toFixed(2)}
function limit(n:number){return n||'不限'}
function rate(n:string){return n==='0'?'不限':BigInt(n).toLocaleString()+' B/s'}
function rejects(s:Snapshot){
  const t=s.transfer
  return BigInt(t.rejectedSend)+BigInt(t.rejectedReceive)+BigInt(t.rejectedUser)
}
const hints=computed(()=>{
  const list:string[]=[],s=status.value,t=traffic.value,w=work.value
  if(!s||!t||!w)return list
  if(w.mode==='auto'&&w.general.target===1&&w.reason==='high-load')list.push('通用池已因高负载降至 1 路')
  if(t.maxSending&&t.sending>=t.maxSending)list.push('发送名额已满')
  if(t.maxReceiving&&t.receiving>=t.maxReceiving)list.push('接收名额已满')
  const recent=history.value.slice(-3)
  if(recent.length===3&&elapsed(s)-elapsed(recent[0])<9000){
    for(const key of poolNames)if(recent.every(x=>x.work[key].queued+x.work[key].waiting>0))
      list.push(pools[key]+'池连续 3 次采样有排队或等待')
  }
  const prev=recent.at(-2)
  if(prev&&rejects(s)>rejects(prev))list.push('自上次采样新增 '+(rejects(s)-rejects(prev))+' 次传输拒绝')
  return list
})
const series=computed(()=>{
  const data=history.value,last=data.at(-1)
  if(!last)return []
  const key=metric.value
  const values=data.map(s=>key==='cpu'?s.work.cpuBusy:s.work[key].queued)
  const top=key==='cpu'?10000:Math.max(1,...values.map(v=>v??0))
  return data.map((s,i)=>{
    const v=values[i],age=elapsed(last)-elapsed(s)
    return {x:600*(1-age/span),y:v===null?null:100-100*v/top,id:s.sequence,age,
      text:(age?Math.round(age/1000)+' 秒前':'最新')+' · '+(key==='cpu'?cpu(v):v+' 项')}
  })
})
const path=computed(()=>series.value.map((p,i,points)=>{
  const prev=points[i-1]
  return p.y===null?'':(prev&&prev.y!==null&&prev.age-p.age<=4800?'L':'M')+p.x+','+p.y
}).join(' '))
const sample=computed(()=>series.value.find(p=>p.id===picked.value)??series.value.at(-1))
function pick(e:PointerEvent){
  const box=(e.currentTarget as HTMLElement).getBoundingClientRect()
  const x=600*(e.clientX-box.left)/box.width
  picked.value=series.value.reduce((a,b)=>Math.abs(a.x-x)<Math.abs(b.x-x)?a:b).id
}
function step(direction:number){
  const values=series.value
  picked.value=values[Math.min(values.length-1,Math.max(0,values.indexOf(sample.value!)+direction))]?.id
}
</script>

<template>
<Teleport to="body">
<dialog ref="dialog" class="server-status" aria-labelledby="monitor-title" @cancel.prevent="emit('close')">
  <header>
    <h2 id="monitor-title">服务器状态</h2>
    <span class="signal" role="status" :class="{live:state==='实时'||state==='轮询'}">{{state}}</span>
    <button v-if="state==='轮询'||state==='正在重试'" @click="reconnect">重连</button>
    <button autofocus @click="emit('close')">关闭</button>
  </header>
  <section v-if="status&&work&&traffic">
    <div class="facts">
      <div>整机 CPU<strong>{{cpu(work.cpuBusy)}}</strong></div>
      <div>工作模式<strong>{{modes[work.mode]}} · {{work.general.target}} 路</strong></div>
      <div>正文发送 / 接收<strong>{{traffic.sending}} / {{traffic.receiving}}</strong></div>
      <div>本次运行时长<strong>{{duration(elapsed(status))}}</strong></div>
    </div>
    <p>最近调度　{{reasons[work.reason]}}　冷却 {{work.cooldownSeconds}} 秒　活动传输 {{work.transfers}} 项</p>
    <ul v-if="hints.length"><li v-for="hint of hints" :key="hint">{{hint}}</li></ul>
    <div class="legend">
      <select v-model="metric" aria-label="趋势指标">
        <option value="cpu">整机 CPU</option>
        <option v-for="k of poolNames" :key="k" :value="k">{{pools[k]}}池排队</option>
      </select>
      <output>{{sample?.text}}</output>
    </div>
    <div class="plot" tabindex="0" role="group" aria-label="最近五分钟，左右键查看样本，End 回到最新"
      @keydown.left.prevent="step(-1)" @keydown.right.prevent="step(1)" @keydown.end.prevent="picked=undefined"
      @blur="picked=undefined" @pointermove="pick" @pointerdown="pick" @pointerleave="e=>{if(e.pointerType==='mouse')picked=undefined}">
      <svg viewBox="0 0 600 100" preserveAspectRatio="none" aria-hidden="true">
        <path v-if="metric==='cpu'&&work.mode==='auto'" d="M0,15 H600 M0,45 H600" stroke-dasharray="5 4" stroke="#82a9cc"/>
        <path :d="path" fill="none" stroke="#1169cb" stroke-width="2" vector-effect="non-scaling-stroke"/>
        <template v-for="p in series" :key="p.id">
          <circle v-if="p.y!==null" :cx="p.x" :cy="p.y" :r="sample===p?3.5:1.2" fill="#085db7"/>
        </template>
        <path v-if="sample" :d="'M'+sample.x+',0 v100'" stroke="#247cc4" opacity=".4"/>
      </svg>
    </div>
    <p class="axis"><span>5 分钟前</span><span v-if="metric==='cpu'&&work.mode==='auto'">虚线为 85% 和 55%</span><span>现在</span></p>
    <h3>工作池</h3>
    <div class="scroll" tabindex="0" aria-label="工作池明细">
      <table>
        <thead><tr><th>类型</th><th>线程 / 目标</th><th>运行</th><th>排队</th><th>等位</th><th>平均等待 ms</th><th>最长 ms</th></tr></thead>
        <tbody><tr v-for="k of poolNames" :key="k">
          <th>{{pools[k]}}</th><td>{{work[k].threads}} / {{work[k].target}}</td>
          <td>{{work[k].running}}</td><td>{{work[k].queued}}</td><td>{{work[k].waiting}}</td>
          <td>{{ms(work[k].averageWaitNs)}}</td><td>{{ms(work[k].maxWaitNs)}}</td>
        </tr></tbody>
      </table>
    </div>
    <details>
      <summary>本次运行累计与峰值</summary>
      <p>模式切换 {{work.modeChanges}} 次　调档 {{work.targetChanges}} 次　增配失败 {{work.provisionFailures}} 次　共享任务 {{work.sharedTasks}} 项</p>
      <div class="scroll" tabindex="0" aria-label="工作池累计">
        <table>
          <thead><tr><th>类型</th><th>提交</th><th>派发</th><th>完成</th><th>取消</th><th>失败</th><th>拒绝</th><th>峰值 运行 / 排队 / 等位</th></tr></thead>
          <tbody><tr v-for="k of poolNames" :key="k">
            <th>{{pools[k]}}</th><td>{{work[k].submitted}}</td><td>{{work[k].dispatched}}</td><td>{{work[k].completed}}</td>
            <td>{{work[k].cancelled}}</td><td>{{work[k].failed}}</td><td>{{work[k].rejected}}</td>
            <td>{{work[k].peakRunning}} / {{work[k].peakQueued}} / {{work[k].peakWaiting}}</td>
          </tr></tbody>
        </table>
      </div>
    </details>
    <h3>传输配额</h3>
    <p>全局发送 {{traffic.sending}} / {{limit(traffic.maxSending)}}　接收 {{traffic.receiving}} / {{limit(traffic.maxReceiving)}}　每用户合计上限 {{limit(traffic.maxUserTransfers)}}</p>
    <p>全局速率上限　发 {{rate(traffic.maxSendRate)}}　收 {{rate(traffic.maxReceiveRate)}}</p>
    <p>每用户速率上限　发 {{rate(traffic.maxUserSendRate)}}　收 {{rate(traffic.maxUserReceiveRate)}}</p>
    <p>累计拒绝　发送 {{traffic.rejectedSend}}　接收 {{traffic.rejectedReceive}}　用户配额 {{traffic.rejectedUser}}</p>
    <footer><span>样本 #{{status.sequence}} · 只读</span><button @click="save">导出 JSON 快照</button></footer>
  </section>
  <p v-else class="empty">{{state==='无访问权限'?'需要有效的管理员登录。':state==='此版本不支持'?'当前服务器暂未支持状态查询。':'正在等待服务器样本…'}}</p>
</dialog>
</Teleport>
</template>

<style scoped>
.server-status{color:#153b60;background:white;border:1px solid #cfdef0;padding:0;border-radius:18px;width:min(780px,94vw);max-width:94vw;max-height:90dvh;box-shadow:0 24px 64px #102f5433;font:14px/1.6 system-ui,sans-serif;font-variant-numeric:tabular-nums;text-align:left}
dialog::backdrop{background:#092b5059}
header,footer,.legend,.axis{display:flex;align-items:center;gap:10px;flex-wrap:wrap;justify-content:space-between}
header{position:sticky;top:0;z-index:1;background:white;padding:14px 22px;border-bottom:1px solid #e1ecf6}
h2,h3,p{margin:0;font:inherit}
h2{font-size:19px;font-weight:700;margin-right:auto}
h3{font-size:16px;font-weight:650;margin:18px 0 6px}
.signal{font-size:13px;color:#8d5207}
.live{color:#107259}
.live::before{content:'';display:inline-block;background:currentColor;width:7px;height:7px;border-radius:100%;margin-right:6px}
section,.empty{padding:18px 22px}
.facts{display:grid;grid-template-columns:repeat(4,1fr);gap:8px;margin-bottom:10px}
.facts div{background:#eff7ff;padding:12px;border-radius:10px;color:#395c80;font-size:13px}
strong{display:block;font-size:19px;color:#135ba9;margin-top:4px}
ul{padding:8px 24px;background:#fff6df;color:#844711;border-radius:8px}
button,select,summary{background:white;color:#0d60aa;border:1px solid #bad5ef;border-radius:9px;min-height:40px;padding:7px 12px;cursor:pointer;font:inherit;transition:background .16s}
summary{margin-top:8px;border:none;box-sizing:border-box}
button:hover,select:hover,summary:hover{background:#e8f4ff}
:focus-visible{outline:3px solid #3989de;outline-offset:1px}
.legend{margin:16px 0 9px}
.plot{background:linear-gradient(#eef7ff,#f9fcff);padding:6px;touch-action:pan-y}
svg{display:block;width:100%;height:108px;overflow:visible}
.axis,footer{color:#486580;font-size:13px}
.scroll{overflow:auto}
table{width:100%;border-collapse:collapse;text-align:right;white-space:nowrap;color:inherit;font:inherit}
th,td{border-bottom:1px solid #e1ecf6;padding:6px 8px}
th{font-weight:600}
th:first-child{text-align:left}
footer{margin-top:14px}
@media(max-width:600px){
  header,section{padding:12px}
  .facts{grid-template-columns:repeat(2,1fr)}
  .facts div{padding:8px}
  strong{font-size:17px}
  h2{font-size:17px}
  header{gap:6px}
  header button{padding:6px 9px}
}
</style>
