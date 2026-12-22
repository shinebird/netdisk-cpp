import {computed,onBeforeUnmount,onMounted,ref,watch} from 'vue'
import {active,type Kind,type Task} from './taskTypes'
import {list,stop} from './taskApi'
import {observe} from './taskProgress'

type Row=Task&{rate?:number;sampled:number}
export function useTasks(kind?:Kind){
  const rows=ref<Row[]>([]),selected=ref(''),loading=ref(false),error=ref(''),live=ref(false)
  const controller=new AbortController(),signal=controller.signal
  const channel=typeof BroadcastChannel!=='undefined'?new BroadcastChannel('netdisk-tasks'):undefined
  let timer:number|undefined,version=0
  const focused=computed(()=>rows.value.find(t=>t.taskId===selected.value&&active(t))||
    rows.value.find(active))
  function merge(task:Task,prev?:Row):Row{
    const now=performance.now()
    if(prev&&prev.createdAtMs===task.createdAtMs){
      if(task.restored&&!prev.restored||task.errorCode==='HISTORY_UNAVAILABLE'&&active(prev))
        return {...task,sampled:now}
      if(prev.state==='UNCERTAIN'&&prev.receiptId&&task.receiptId===prev.receiptId&&
         (task.receiptRecovered||task.state==='UNCERTAIN'&&task.errorCode==='PUBLICATION_UNCERTAIN'))
        return {...task,sampled:now}
      if(!active(prev)||prev.state==='STOPPING'&&active(task)&&task.state!=='STOPPING'||
         prev.state==='RUNNING'&&task.state==='QUEUED')return prev
      const delta=Number(task.progress.transferredBytes)-Number(prev.progress.transferredBytes)
      if(delta<0)return prev
      const elapsed=now-prev.sampled
      if(elapsed<200)return {...task,sampled:prev.sampled,rate:prev.rate}
      return {...task,rate:delta*1000/elapsed,sampled:now}
    }
    return {...task,sampled:now}
  }
  function update(task:Task){
    if(signal.aborted)return
    const i=rows.value.findIndex(t=>t.taskId===task.taskId)
    if(i>=0)rows.value[i]=merge(task,rows.value[i])
    else rows.value.unshift(merge(task))
  }
  function follow(task:Task){
    version++
    update(task)
    selected.value=task.taskId
    channel?.postMessage('refresh')
  }
  async function refresh(){
    if(loading.value||signal.aborted)return
    loading.value=true
    const run=version
    try{
      const items=await list(signal)
      if(run!==version||signal.aborted)return
      rows.value=items.filter(t=>!kind||kind===t.kind).map(t=>{
        const old=rows.value.find(p=>p.taskId===t.taskId)
        if(old&&live.value&&focused.value?.taskId===t.taskId&&active(t))return old
        return merge(t,old)
      })
      error.value=''
    }catch(e){if(!signal.aborted)error.value=e instanceof Error?e.message:'任务列表暂时不可用。'}
    finally{
      loading.value=false
      clearTimeout(timer)
      if(!signal.aborted)timer=window.setTimeout(refresh,document.hidden?15000:
        rows.value.some(active)&&!live.value?1500:5000)
    }
  }
  watch(()=>focused.value?.taskId,(_,__,cleanup)=>{
    if(focused.value)cleanup(observe(focused.value,update,v=>{live.value=v}))
  })
  async function requestStop(task:Task){
    if(!confirm('停止此任务？已写入的文件可能保留，之后需要重新发起传输。'))return
    try{
      follow(await stop(task.taskId,signal))
      error.value=''
    }catch(e){if(!signal.aborted)error.value=e instanceof Error?e.message:'无法确定停止结果，请刷新。'}
  }
  onMounted(()=>{
    channel?.addEventListener('message',refresh)
    document.addEventListener('visibilitychange',refresh,{signal})
    void refresh()
  })
  onBeforeUnmount(()=>{controller.abort();clearTimeout(timer);channel?.close()})
  return {rows,live,selected,loading,error,follow,refresh,requestStop,focused}
}
