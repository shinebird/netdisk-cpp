import {auth} from '../toolApi'
import {checkTask,type Task} from './taskTypes'

// Each connection starts from a fresh snapshot. Do not apply a partial or out-of-order frame.
function decoder(){
  let items=new Map<string,Task>(),sequence=0n
  return (data:string)=>{
    const frame=JSON.parse(data)
    if(frame.type==='heartbeat'&&sequence)return
    const first=sequence===0n
    if(frame.type!==(first?'snapshot':'delta')||frame.sequence!==String(sequence+1n)||
      first&&frame.version!==1)throw new Error()
    const next=new Map(items),changed=new Set<string>()
    let membership=false
    const changes=first?frame.tasks:frame.upsert
    if(!Array.isArray(changes)||!first&&!Array.isArray(frame.removed))throw new Error()
    for(const value of changes){
      const task=checkTask(value)
      if(changed.has(task.taskId))throw new Error()
      changed.add(task.taskId)
      if(!items.has(task.taskId))membership=true
      next.set(task.taskId,task)
    }
    if(!first)for(const id of frame.removed){
      if(changed.has(id)||!next.delete(id))throw new Error()
      membership=true
    }
    if(!first&&(membership||frame.order!==undefined)){
      const order=frame.order
      if(!Array.isArray(order)||order.length!==next.size||new Set(order).size!==next.size||
        order.some(id=>!next.has(id)))throw new Error()
      items=new Map(order.map(id=>[id,next.get(id)!]))
    }else items=next
    sequence++
    return {tasks:[...items.values()],first,changed}
  }
}

export function observeList(signal:AbortSignal,apply:(items:Task[],first:boolean,changed:Set<string>)=>void,
                            offline:(expired:boolean)=>void){
  let socket:WebSocket|undefined,timer:number|undefined,failures=0
  function retry(expired=false){
    clearTimeout(timer)
    if(signal.aborted)return
    offline(expired)
    if(!expired)timer=window.setTimeout(connect,Math.min(15000,1000*2**Math.min(failures++,4)))
  }
  async function connect(){
    if(signal.aborted)return
    try{
      const login=auth()
      const response=await fetch('/service/websocket/ticket',{
        method:'POST',headers:{...login,'Content-Type':'application/json'},body:'{}',
        signal:AbortSignal.any([signal,AbortSignal.timeout(10000)]),redirect:'error',cache:'no-store'
      })
      if(signal.aborted)return
      if(response.status===401||response.status===403)return retry(true)
      if(!response.ok)throw new Error()
      auth()
      const decode=decoder()
      const ws=socket=new WebSocket('wss://'+location.host+'/webSocket/transferTasks/websocket')
      function watchdog(){
        clearTimeout(timer)
        timer=window.setTimeout(()=>ws.close(),30000)
      }
      watchdog()
      ws.onopen=()=>{
        if(socket!==ws||signal.aborted)return
        ws.send(JSON.stringify({action:'subscribe',version:1,username:login.username}))
      }
      ws.onmessage=event=>{
        if(signal.aborted||ws!==socket||ws.readyState!==WebSocket.OPEN)return
        try{
          auth()
          if(typeof event.data!=='string'||event.data.length>4*1024*1024)throw new Error()
          const update=decode(event.data)
          if(update)apply(update.tasks,update.first,update.changed)
          watchdog()
          failures=0
        }catch{ws.close()}
      }
      ws.onclose=event=>{
        if(signal.aborted||ws!==socket)return
        socket=undefined
        retry(event.code===1008)
      }
    }catch{retry()}
  }
  signal.addEventListener('abort',()=>{clearTimeout(timer);socket?.close()},{once:true})
  void connect()
}
