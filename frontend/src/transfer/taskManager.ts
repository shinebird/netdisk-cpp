import {computed,onBeforeUnmount,onMounted,ref,watch} from 'vue'
import {active,type Kind,type Task} from './taskTypes'
import {list,stop,rename,changeRate,manage,outcomes,type ManagementAction} from './taskApi'
import {observe} from './taskProgress'
import {observeList} from './taskListProgress'
import {capabilities} from '../toolApi'

type Row=Task&{rate?:number;sampled:number}
export function useTasks(kind?:Kind){
  const rows=ref<Row[]>([]),selected=ref(''),loading=ref(false),error=ref(''),live=ref(false)
  const multi=ref<boolean>(),persistent=ref<boolean>()
  const naming=ref(false),rateControl=ref(false)
  const batchSize=ref(0),managing=ref(false),notice=ref('')
  const controller=new AbortController(),signal=controller.signal
  const channel=typeof BroadcastChannel!=='undefined'?new BroadcastChannel('netdisk-tasks'):undefined
  let timer:number|undefined,version=0
  const expired=ref(false)
  const focused=computed(()=>rows.value.find(t=>t.taskId===selected.value&&active(t))||
    rows.value.find(active))
  function merge(task:Task,prev?:Row):Row{
    const now=performance.now()
    if(prev&&prev.createdAtMs===task.createdAtMs&&prev.instanceId===task.instanceId){
      if((task.limitVersion??0)<(prev.limitVersion??0))
        task={...task,limitVersion:prev.limitVersion,limitBytesPerSecond:prev.limitBytesPerSecond,
          effectiveLimitBytesPerSecond:prev.effectiveLimitBytesPerSecond}
      else if((task.limitVersion??0)>(prev.limitVersion??0))
        prev={...prev,limitVersion:task.limitVersion,limitBytesPerSecond:task.limitBytesPerSecond,
          effectiveLimitBytesPerSecond:task.effectiveLimitBytesPerSecond}
      // Name updates are independent of execution progress and can arrive out of order.
      if((task.nameVersion??0)<(prev.nameVersion??0))
        task={...task,displayName:prev.displayName,nameVersion:prev.nameVersion}
      else if(task.nameVersion!==prev.nameVersion)
        prev={...prev,displayName:task.displayName,nameVersion:task.nameVersion}
      if(task.restored&&!prev.restored||task.errorCode==='HISTORY_UNAVAILABLE'&&active(prev))
        return {...task,sampled:now}
      if(prev.state==='UNCERTAIN'&&prev.receiptId&&task.receiptId===prev.receiptId&&
         (task.receiptRecovered||task.state==='UNCERTAIN'&&task.errorCode==='PUBLICATION_UNCERTAIN'))
        return {...task,sampled:now}
      if(!active(prev))return task.hidden===prev.hidden?prev:{...prev,hidden:task.hidden}
      if(prev.state==='STOPPING'&&active(task)&&task.state!=='STOPPING'||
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
  async function saveRate(task:Task,rate:number){
    try{
      const result=await changeRate(task,rate,signal)
      if(!signal.aborted){
        update(result)
        channel?.postMessage('refresh')
      }
    }catch(e){
      if(!signal.aborted)void refresh()
      throw e
    }
  }
  async function saveName(task:Task,text:string){
    try{
      const result=await rename(task,text,signal)
      if(signal.aborted)return
      const row=rows.value.find(t=>t.taskId===task.taskId&&t.instanceId===task.instanceId)
      if(row&&(row.nameVersion??0)<result.nameVersion!){
        row.displayName=result.displayName
        row.nameVersion=result.nameVersion
      }
      channel?.postMessage('refresh')
    }catch(e){
      if(!signal.aborted)void refresh()
      throw e
    }
  }
  function follow(task:Task){
    version++
    update(task)
    selected.value=task.taskId
    channel?.postMessage('refresh')
  }
  function pushed(items:Task[],first:boolean,changed:Set<string>){
    if(signal.aborted)return
    ++version
    clearTimeout(timer)
    const old=new Map(rows.value.map(t=>[t.taskId,t]))
    rows.value=items.filter(t=>!kind||t.kind===kind).map(t=>{
      const prev=old.get(t.taskId)
      if(!first&&prev&&!changed.has(t.taskId))return prev
      const row=merge(t,prev)
      return first?{...row,rate:undefined,sampled:performance.now()}:row
    })
    live.value=true
    error.value=''
  }
  // Unchanged rows produce no delta. Retire old speed samples locally.
  watch(()=>multi.value&&live.value,(enabled,_,cleanup)=>{
    if(!enabled)return
    const clock=window.setInterval(()=>{
      const now=performance.now()
      for(const row of rows.value)
        if(row.state==='RUNNING'&&row.rate&&now-row.sampled>2000)row.rate=0
    },1000)
    cleanup(()=>clearInterval(clock))
  })
  function autoRefresh(){
    if(!expired.value&&!(multi.value&&live.value))void refresh()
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
        if(!multi.value&&old&&live.value&&focused.value?.taskId===t.taskId&&active(t))return old
        return merge(t,old)
      })
      error.value=''
    }catch(e){if(!signal.aborted&&run===version)error.value=e instanceof Error?e.message:'任务列表暂时不可用。'}
    finally{
      loading.value=false
      clearTimeout(timer)
      if(!signal.aborted&&!expired.value&&!(multi.value&&live.value))timer=window.setTimeout(autoRefresh,document.hidden?15000:
        rows.value.some(active)&&!live.value?1500:5000)
    }
  }
  watch(()=>multi.value===false?focused.value?.taskId:undefined,(id,_,cleanup)=>{
    if(id&&focused.value)cleanup(observe(focused.value,update,v=>{live.value=v}))
  })
  async function manageTasks(action:ManagementAction,items:Task[]){
    if(managing.value||!items.length||!batchSize.value||expired.value||items.some(t=>!t.instanceId))return false
    const targets=items.slice()
    const prompt=action==='stop'?`请求停止 ${targets.length} 项任务？已写入的文件可能保留，停止后需重新发起传输。`:
      action==='hide'?`隐藏 ${targets.length} 条记录？文件不受影响，可在「已隐藏」中恢复显示。`+
        (targets.some(t=>t.state!=='SUCCEEDED')?'\n包含失败或停止的任务，请核对可能已写入的文件。':''):
        `恢复显示 ${targets.length} 条记录？`
    if(!confirm(prompt))return false
    const counts=new Map<keyof typeof outcomes,number>()
    const summary=()=>[...counts].map(([k,n])=>`${outcomes[k]} ${n} 项`).join('，')
    managing.value=true
    let done=0
    try{
      while(done<targets.length){
        const batch=targets.slice(done,done+batchSize.value)
        notice.value=`正在处理第 ${1+Math.floor(done/batchSize.value)} / ${Math.ceil(targets.length/batchSize.value)} 批`
        const results=await manage(action,batch,signal)
        for(const result of results)counts.set(result,(counts.get(result)??0)+1)
        done+=batch.length
      }
      notice.value=summary()
      return true
    }catch{
      if(!signal.aborted)notice.value=[summary(),'本批结果未确认，已停止后续操作。请刷新核对。'].filter(Boolean).join('。')
      return false
    }finally{
      managing.value=false
      if(!signal.aborted){
        channel?.postMessage('refresh')
        autoRefresh()
      }
    }
  }
  async function requestStop(task:Task){
    if(batchSize.value&&task.instanceId)return manageTasks('stop',[task])
    if(!confirm('停止此任务？已写入的文件可能保留，之后需要重新发起传输。'))return
    try{
      follow(await stop(task.taskId,signal))
      error.value=''
    }catch(e){if(!signal.aborted)error.value=e instanceof Error?e.message:'无法确定停止结果，请刷新。'}
  }
  onMounted(async()=>{
    channel?.addEventListener('message',autoRefresh)
    document.addEventListener('visibilitychange',autoRefresh,{signal})
    void refresh()
    const caps=await capabilities()
    if(signal.aborted)return
    if(caps)persistent.value=caps.taskHistory?.persistent??false
    const capsManagement=caps?.taskManagement
    rateControl.value=caps?.transferLimits?.version===1&&caps.transferLimits.dynamicTaskRate
    naming.value=caps?.taskNaming?.version===1&&caps.taskNaming.rename
    if(capsManagement?.version===1&&capsManagement.batchStop&&capsManagement.historyVisibility&&
       Number.isSafeInteger(capsManagement.maxItems)&&capsManagement.maxItems>0)
      batchSize.value=Math.min(100,capsManagement.maxItems)
    multi.value=caps?.taskListWebSocket?.version===1
    if(multi.value)observeList(signal,pushed,denied=>{
      live.value=false
      expired.value=denied
      if(denied){
        ++version
        clearTimeout(timer)
        error.value='登录已失效或无权订阅，请重新登录。'
      }else autoRefresh()
    })
  })
  onBeforeUnmount(()=>{controller.abort();clearTimeout(timer);channel?.close()})
  return {rateControl,saveRate,naming,saveName,batchSize,managing,notice,manageTasks,rows,multi,expired,persistent,live,selected,loading,error,follow,refresh,requestStop,focused}
}
