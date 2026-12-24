import {matches,storedLogin} from '../session'

export const pools={general:'通用',archive:'归档',upload:'上传',extraction:'解包',login:'登录'}
export type Pool=keyof typeof pools
export const poolNames=Object.keys(pools) as Pool[]
export const modes={auto:'自动',dedicated:'独立',compact:'紧凑',shared:'共享'}
export const reasons={startup:'启动',manual:'手动切换','high-load':'高负载降档','low-load':'低负载升档'}

function check(ok:boolean):asserts ok {if(!ok)throw new Error('状态数据无效')}
function small(n:unknown){
  check(typeof n==='number'&&Number.isInteger(n)&&n>=0&&n<=0xffffffff)
  return n
}
function counter(n:unknown){
  check(typeof n==='string'&&/^(0|[1-9]\d{0,19})$/.test(n)&&BigInt(n)<2n**64n)
  return n
}
function fields<T extends string,V>(obj:any,parse:(x:unknown)=>V,...keys:T[]){
  return Object.fromEntries(keys.map(k=>[k,parse(obj[k])])) as Record<T,V>
}
function pool(obj:any){
  return {...fields(obj,small,'threads','target','running','queued','waiting','peakRunning','peakQueued','peakWaiting'),
    ...fields(obj,counter,'dispatched','submitted','completed','cancelled','failed','rejected','totalWaitNs','averageWaitNs','maxWaitNs')}
}
// Only expose the public counters, including in downloaded reports.
export function parseStatus(data:any){
  check(data?.version===1&&typeof data.instance==='string'&&/^[0-9a-f]{32}$/.test(data.instance))
  const w=data.work,t=data.transfer
  check(typeof w.mode==='string'&&Object.hasOwn(modes,w.mode)&&typeof w.reason==='string'&&Object.hasOwn(reasons,w.reason))
  check(w.cpuBusy===null||small(w.cpuBusy)<=10000)
  const sequence=counter(data.sequence)
  check(sequence!=='0')
  return {version:1,instance:data.instance as string,sequence,uptimeMs:counter(data.uptimeMs),
    work:{mode:w.mode as keyof typeof modes,reason:w.reason as keyof typeof reasons,cpuBusy:w.cpuBusy as number|null,
      ...fields(w,small,'cooldownSeconds','transfers'),
      ...fields(w,counter,'modeChanges','targetChanges','sharedTasks','provisionFailures'),
      ...fields(w,pool,...poolNames)},
    transfer:{...fields(t,small,'sending','receiving','maxSending','maxReceiving','maxUserTransfers'),
      ...fields(t,counter,'maxSendRate','maxReceiveRate','maxUserSendRate','maxUserReceiveRate','rejectedSend','rejectedReceive','rejectedUser')}}
}
export type Snapshot=ReturnType<typeof parseStatus>
export type State='连接中'|'实时'|'轮询'|'已暂停'|'正在重试'|'无访问权限'|'此版本不支持'
export function subscribe(signal:AbortSignal,show:(data:Snapshot)=>void,change:(s:State)=>void){
  const login=storedLogin()
  let timer:number|undefined,ws:WebSocket|undefined,stopped=false
  const active=()=>!stopped&&!signal.aborted&&matches(login)
  function stop(){stopped=true;clearTimeout(timer);ws?.close()}
  signal.addEventListener('abort',stop,{once:true})
  async function request(ticket:boolean){
    const r=await fetch(ticket?'/service/websocket/ticket':'/service/server/status',{
      ...(ticket?{method:'POST',headers:{...login,'Content-Type':'application/json'},body:'{}'}:{headers:login}),
      redirect:'error',cache:'no-store',signal:AbortSignal.any([signal,AbortSignal.timeout(6000)])})
    if(active()&&(r.status===401||r.status===403||(!ticket&&r.status===404))){
      stop()
      change(r.status===404?'此版本不支持':'无访问权限')
    }
    if(!r.ok||!active())throw new Error()
    return r
  }
  async function poll(){
    if(!active())return
    try{
      const data=parseStatus(await (await request(false)).json())
      if(active()){show(data);change('轮询')}
    }catch{if(active())change('正在重试')}
    if(active())timer=window.setTimeout(poll,2000)
  }
  async function connect(){
    try{
      await request(true)
      if(!active())return
      const socket=ws=new WebSocket('wss://'+location.host+'/webSocket/transferTasks/websocket')
      function fallback(){
        if(!active()||ws!==socket)return
        clearTimeout(timer)
        ws=undefined
        socket.close()
        change('正在重试')
        void poll()
      }
      function watchdog(){clearTimeout(timer);timer=window.setTimeout(fallback,9000)}
      watchdog()
      socket.onopen=()=>{
        if(active()&&ws===socket)socket.send(JSON.stringify({action:'subscribeServerStatus',version:1,username:login.username}))
      }
      socket.onmessage=event=>{
        if(!active()||ws!==socket)return
        try{
          check(typeof event.data==='string'&&event.data.length<65536)
          const frame=JSON.parse(event.data)
          if(frame.type==='heartbeat')return
          check(frame.type==='serverStatus'&&frame.version===1&&frame.status?.sequence===frame.sequence)
          show(parseStatus(frame.status))
          change('实时')
          watchdog()
        }catch{fallback()}
      }
      socket.onclose=fallback
    }catch{void poll()}
  }
  void connect()
}
