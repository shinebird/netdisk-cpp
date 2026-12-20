import {computed,onUnmounted,reactive,ref,shallowReactive} from 'vue'
import {auth} from '../toolApi'
import {control,discover,UploadError,validate} from './uploadApi'
import {HashClient,SourceError} from './hashClient'
import {legacyUpload} from './legacyUpload'
import {remove,restore,type RecordData} from './uploadStore'
import {checkReceipt,checkSession,randomId,transfer,type Task} from './transfer'

const message=(e:unknown)=>e instanceof Error?e.message:'无法完成上传'
export const finished=(t:Task)=>['done','skipped','canceled','expired'].includes(t.state)
const taskFor=(data:RecordData,file?:File)=>shallowReactive<Task>({
  data:reactive(data),file,state:file?'queued':'paused',sent:data.offset,rate:0,cancel:false,
  phase:file?'等待上传':'请选择原文件继续'
})

export function useUploads(refresh:(dir:string)=>void) {
  const owner=auth().username
  const tasks=shallowReactive<Task[]>([])
  const error=ref(''),ready=ref(false),step=ref(0)
  const page=new AbortController()
  let current:{task:Task;controller:AbortController}|undefined
  let cached:{file:File;hash:HashClient}|undefined
  const release=()=>{cached?.hash.close();cached=undefined}
  const stop=()=>{current?.controller.abort();release()}
  onUnmounted(()=>{page.abort();stop()})
  window.addEventListener('storage',()=>{
    if(owner!==auth().username||!auth().Token){
      page.abort()
      stop()
      tasks.splice(0)
      location.reload()
    }
  },{signal:page.signal})

  async function recover() {
    const local=await restore(owner)
    for(const data of local){
      const t=taskFor(data)
      tasks.push(t)
      if(!data.uploadId)continue
      try{
        const s=await control(owner,'status',{uploadId:data.uploadId},page.signal)
        checkSession(data,s)
        if(s.state==='COMMITTED'){
          t.state=checkReceipt(data,s.receipt)
          t.phase='已核实上传回执'
        }else if(s.state==='EXPIRED'||s.state==='ABORTED'){
          t.state=s.state==='EXPIRED'?'expired':'canceled'
          t.phase=s.state==='EXPIRED'?'已过期':'已取消'
        }else{
          t.sent=t.data.offset=Number(s.committedOffset)
          t.data.prefix=s.prefixSha256
          t.data.expires=s.expiresAtMs
          t.phase=s.state==='IN_DOUBT'?'发布结果待核实，请核对目标文件':
            data.sha256?'请继续提交或查询回执':'请选择原文件继续'
        }
        if(finished(t))await remove(data)
      }catch(e){fail(t,e)}
    }
    // Query only live states. Do not download the user's entire receipt history.
    for(const state of ['OPEN','READY','VERIFYING','WRITING','PUBLISHING','IN_DOUBT']){
      const {uploads}=await control(owner,'list',{state,limit:128},page.signal)
      for(const s of uploads){
        validate(s)
        if(tasks.some(({data:d})=>d.uploadId===s.uploadId||(!d.uploadId&&d.requestId&&
          d.fileName===s.fileName&&d.directory===s.directory&&d.size===Number(s.fileSize))))continue
        const t=taskFor({owner,key:s.uploadId,uploadId:s.uploadId,requestId:'',confirmed:false,
          fileName:s.fileName,directory:s.directory,size:Number(s.fileSize),
          prefix:s.prefixSha256,offset:Number(s.committedOffset),expires:s.expiresAtMs})
        t.phase=s.state==='IN_DOUBT'?'发布结果待核实，请核对目标文件':'服务器任务，请选择原文件继续'
        tasks.push(t)
      }
    }
  }

  async function initialize(){
    error.value=''
    try{
      const caps=await discover(owner)
      step.value=caps?.resumableUpload?.checkpointBytes||0
      if(step.value){
        try{await recover()}
        catch(e){error.value='读取历史任务失败，刷新后可重试。'+message(e)}
      }
      ready.value=true
      return caps
    }catch(e){error.value='未能确认上传能力，请刷新后重试。'+message(e)}
  }

  function fail(t:Task,e:unknown){
    t.phase=message(e)
    if(e instanceof SourceError)t.file=undefined
    t.state=e instanceof UploadError&&[404,410].includes(e.status)?'expired':'error'
  }

  function enqueue(files:File[],directory:string){
    if(!ready.value||directory==='root')return
    for(const file of files){
      if(file.webkitRelativePath||!Number.isSafeInteger(file.size)){
        error.value='请选择普通文件。上传文件夹请使用批量上传。'
        continue
      }
      const t=taskFor({owner,key:randomId(),requestId:'',confirmed:false,directory,
        fileName:file.name,size:file.size,modified:file.lastModified,offset:0},file)
      tasks.push(t)
    }
    void pump()
  }

  async function run(t:Task,signal:AbortSignal) {
    const d=t.data
    if(!step.value){
      if(!t.file||d.uploadId||d.requestId)throw new Error('已有任务不能切换到普通上传')
      t.phase='普通上传中'
      return await legacyUpload(owner,d.directory,t.file,signal,n=>{t.sent=n})?'done':'skipped'
    }
    const execute=()=>transfer(t,step.value,signal,()=>{
      const file=t.file!
      if(cached?.file!==file){release();cached={file,hash:new HashClient()}}
      return cached.hash
    })
    if(!navigator.locks)return execute()
    return navigator.locks.request('netdisk-upload:'+owner,{ifAvailable:true},lock=>{
      if(!lock)throw new Error('另一个标签页正在上传，请稍后重试')
      return execute()
    })
  }

  async function pump(){
    if(current||page.signal.aborted)return
    for(;;){
      const t=tasks.find(t=>t.state==='queued')
      if(!t||page.signal.aborted)return
      const controller=new AbortController()
      current={task:t,controller}
      t.state='running'
      try{
        const result=await run(t,controller.signal)
        t.state=result
        t.phase={done:'上传成功',skipped:'已跳过',canceled:'已取消'}[result]
        if(result==='done'){
          t.sent=t.data.offset=t.data.size
          refresh(t.data.directory)
        }
        if(step.value)await remove(t.data).catch(()=>{error.value='本地记录清理失败，请刷新后核对回执'})
      }catch(e){
        if(controller.signal.aborted){
          t.state=t.cancel?'queued':'paused'
          t.phase=t.cancel?'等待取消':'已暂停'
        }else fail(t,e)
      }finally{
        if(t.state!=='paused'||cached?.hash.interrupted)release()
        if(finished(t))t.file=undefined
        t.rate=0
        current=undefined
      }
    }
  }

  function pause(t:Task) {
    if(t.cancel)return
    if(current?.task===t)current.controller.abort()
    else if(t.state==='queued'){t.state='paused';t.phase='已暂停'}
  }
  function resume(t:Task,file?:File){
    if(t.state!=='paused'&&t.state!=='error')return
    if(file){
      const d=t.data
      if(file.name!==d.fileName||file.size!==d.size){
        t.phase='文件名或大小不一致，请重新选择原文件'
        return
      }
      if(d.modified!==undefined&&d.modified!==file.lastModified&&
        !confirm('修改时间不同，请确认选择的是原文件。继续后仍会核对已上传部分。'))return
      t.file=file
    }
    t.cancel=false
    t.state='queued'
    t.phase='等待上传'
    void pump()
  }
  function cancel(t:Task){
    if(!confirm('取消上传“'+t.data.fileName+'”？未发布的数据将被放弃，已发布文件会保留。'))return
    if(!t.data.requestId&&!t.data.uploadId&&current?.task!==t){
      t.state='canceled';t.phase='已取消';t.file=undefined
      return
    }
    t.cancel=true
    if(current?.task===t)current.controller.abort()
    else {t.state='queued';t.phase='等待取消';void pump()}
  }
  function clear(){
    for(let i=tasks.length-1;i>=0;--i){
      const t=tasks[i]
      if(!finished(t)&&(step.value||t.state!=='error'))continue
      if(t.state==='expired')void remove(t.data).catch(()=>{error.value='清理本地任务失败'})
      tasks.splice(i,1)
    }
  }
  const summary=computed(()=>{
    const count=(s:Task['state'])=>tasks.filter(t=>t.state===s).length
    const left=tasks.filter(t=>!finished(t)&&t.state!=='error').length
    return (left?'待处理 '+left+' · ':count('error')?'上传中断：':'上传完成：')+'成功 '+count('done')+'，跳过 '+count('skipped')+
      '，失败 '+(count('error')+count('expired'))+(count('canceled')?'，取消 '+count('canceled'):'')
  })
  return {tasks,error,ready,step,initialize,enqueue,pause,resume,cancel,clear,summary}
}
