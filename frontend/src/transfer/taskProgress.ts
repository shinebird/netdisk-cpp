import {auth} from '../toolApi'
import {active,checkTask,type Task} from './taskTypes'

interface Channel{
  close():void
  send(data:string):void
  onopen:()=>void
  onclose:()=>void
  onmessage:(event:MessageEvent)=>void
}
declare const SockJS:new(url:string)=>Channel

// A single focused subscription per page. The task list remains available over HTTPS.
export function observe(task:Task,update:(value:Task)=>void,connected:(live:boolean)=>void){
  const controller=new AbortController()
  const {signal}=controller
  let channel:Channel|undefined,timer:number|undefined
  function retry(){
    connected(false)
    if(!signal.aborted)timer=window.setTimeout(connect,3000)
  }
  async function connect(){
    try{
      const reply=await fetch('/service/websocket/ticket',{
        method:'POST',headers:{...auth(),'Content-Type':'application/json'},body:'{}',
        signal:AbortSignal.any([signal,AbortSignal.timeout(10000)]),redirect:'error',cache:'no-store'
      })
      if(signal.aborted||reply.status===401)return
      if(!reply.ok)throw new Error()
      const route=task.kind==='BATCH_UPLOAD'?'batchUploadFiles':'downloadAndExtract'
      const socket=channel=new SockJS(location.origin+'/webSocket/'+route)
      function watchdog(){
        clearTimeout(timer)
        timer=window.setTimeout(()=>socket.close(),8000)
      }
      watchdog()
      socket.onopen=()=>socket.send(JSON.stringify({taskId:task.taskId}))
      socket.onmessage=event=>{
        if(signal.aborted||channel!==socket)return
        try{
          const data=JSON.parse(event.data)
          if(data.taskId!==task.taskId)return
          const snapshot=checkTask(data,task.taskId)
          watchdog()
          connected(true)
          update(snapshot)
          if(!active(snapshot))close()
        }catch{socket.close()}
      }
      socket.onclose=()=>{
        if(signal.aborted||channel!==socket)return
        clearTimeout(timer)
        channel=undefined
        retry()
      }
    }catch{retry()}
  }
  function close(){
    controller.abort()
    clearTimeout(timer)
    channel?.close()
    connected(false)
  }
  void connect()
  return close
}
