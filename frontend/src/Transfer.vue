<script setup lang="ts">
import {computed,nextTick,onMounted,onBeforeUnmount,reactive,ref,watch} from 'vue'
import RateInput from './transfer/RateInput.vue'
import TransferTasks from './TransferTasks.vue'
import {taskName} from './transfer/taskTypes'
import {usePreflight} from './transfer/preflight'
import IntegrityPanel from './integrity/IntegrityPanel.vue'
import type {IntegritySupport} from './integrity/integrityApi'
import PreflightResult from './transfer/PreflightResult.vue'
import {startTask} from './transfer/taskApi'
import {archivePreview,archiveSelection} from './transfer/archiveSelection'
import ArchiveOptions from './ArchiveOptions.vue'
import {auth,bytes,linkMethods,linkProfiles,capabilities,parseCapabilities,encode,legacy,post,saved,type Profile} from './toolApi'
const props=defineProps<{upload:boolean}>()
const emit=defineEmits<{tasks:[supported:boolean]}>()
const tasks=ref<InstanceType<typeof TransferTasks>>()
const integrity=ref<IntegritySupport>()
const check=usePreflight(),preflight=ref(false)
const background=ref(false),checking=ref(true)
const naming=ref(false),name=ref(''),rateControl=ref(false),rate=ref<number>()
const canPull=ref(false),pull=ref(false),paths=ref(''),digest=ref('')
const grpcSupported=ref(false), verifiedSupported=ref(false), peerProtocol=ref<'http'|'grpc'|'verified'|'java'>('http')
const grpcPort=ref<number>(), conflict=ref<'error'|'overwrite'|'skip'|'skip-identical'|'overwrite-if-different'>('error')
const confirmed=computed(()=>conflict.value==='overwrite'),skipSupported=ref(false)
const identicalSupported=ref(false),differentSupported=ref(false)
const comparing=computed(()=>conflict.value==='skip-identical'||conflict.value==='overwrite-if-different')
const kind=props.upload?'BATCH_UPLOAD':'DOWNLOAD_AND_EXTRACT'
const page=new AbortController()
const tool=props.upload?'batchUploadFiles':'downloadAndExtract'
const fields=reactive({host:'',username:'',password:'',source:'',dest:''})
const canLimit=computed(()=>rateControl.value&&(props.upload||pull.value||/^https?:\/\//i.test(fields.source.trim())))
const proxy=reactive(saved('proxyOptions',{useProxy:false,proxy:{hostname:'',port:-1}}))
const socksSupported=ref(false)
const proxyType=ref(saved<'http'|'socks5'>('transferProxyType','http'))
const proxyUsername=ref(''), proxyPassword=ref('')
watch(proxyType,value=>localStorage.setItem('transferProxyType',JSON.stringify(value)))
const outboundSupported=ref(false), hello=ref(''), customHello=ref<number>()
function helloOptions(){
  if(!hello.value)return {}
  const n=hello.value==='custom'?customHello.value:Number(hello.value)
  if(!outboundSupported.value||n===undefined||!Number.isInteger(n)||(n!==0&&(n<64||n>16384)))
    throw new Error('请填写 64 至 16384 的整数，或选择关闭分段。')
  return {tlsHelloRecordBytes:n}
}
function proxyOptions() {
  if (!proxy.useProxy) return {}
  const address={proxyHostName:proxy.proxy.hostname,proxyPort:Number(proxy.proxy.port)}
  if (proxyType.value==='http') return address
  if (!socksSupported.value) throw new Error('当前服务器不支持 SOCKS5 代理')
  if (Boolean(proxyUsername.value)!==Boolean(proxyPassword.value)) throw new Error('请同时填写代理用户名和密码')
  const credentials=proxyUsername.value?{proxyUsername:proxyUsername.value,proxyPassword:proxyPassword.value}:{}
  return {...address,proxyType:'socks5',...credentials}
}
watch(proxy,()=>localStorage.setItem('proxyOptions',JSON.stringify(proxy)))
const profiles=ref<Profile[]>(legacy), local=ref<Profile[]>([]), archive=ref<{method:string;level:number;codec?:string}>({method:'zip',level:9})
const checkedTransfer=computed(()=>pull.value||peerProtocol.value==='grpc'||peerProtocol.value==='verified')
const methods=ref<string[]>([]),preserveLinks=ref(false),copyLinks=ref(false)
const linked=computed(()=>linkProfiles(profiles.value,methods.value))
const canPreserve=computed(()=>background.value&&(props.upload||pull.value)&&checkedTransfer.value&&linked.value.length>0)
watch(preserveLinks,()=>{copyLinks.value=false;conflict.value='error'})
watch(copyLinks,()=>{conflict.value='error'})
function linkOptions(){
  return preserveLinks.value?{preserveLinks:true,linkFallback:copyLinks.value?'copy':'error'}:{}
}
const treeSupported=ref(false),keepTree=ref(false),basePath=ref('')
const treeMode=computed(()=>(props.upload||pull.value)&&keepTree.value)
const selectedPaths=computed(()=>paths.value.split(/\r?\n/).map(p=>p.trim().replace(/^"(.*)"$/,'$1')).filter(Boolean))
const treeNames=computed(()=>treeMode.value&&basePath.value?
  archivePreview(selectedPaths.value.map(absolutePath=>({absolutePath})),basePath.value):[])
watch(keepTree,enabled=>{
  if(!props.upload)return
  if(enabled){
    if(fields.source)paths.value=sources().join('\n')
  }else if(selectedPaths.value.some(p=>p.includes(';'))){
    fields.source=''
    notice.value='路径含分号，已保留多行清单。重新勾选「保留目录结构」即可查看。'
  }else fields.source=selectedPaths.value.join(';')
})
const javaProfiles=computed(()=>local.value.filter(p=>legacy.some(old=>old.method===p.method)&&
  (p.method!=='zip'||p.codec==='deflate')))
const busy=ref(false), stopping=ref(false), started=ref(false), notice=ref(''), error=ref(''), probing=ref(false)
const stats=ref<Record<string,any>>({}), session=ref<number>(), phase=ref('等待开始')
interface Socket {close():void;send(message:string):void;onopen:(()=>void)|null;onclose:(()=>void)|null;onmessage:((e:MessageEvent)=>void)|null}
declare const SockJS:new(url:string)=>Socket
let socket:Socket|undefined, timer:number|undefined, generation=0, probeVersion=0
function origin(){
  if(!fields.host.trim()||/[/?#@\\]/.test(fields.host))throw new Error('请输入远端服务器的主机名和端口')
  return new URL('https://'+fields.host.trim()).origin
}
async function credentials(queryCapabilities=false){
  const url=origin()
  const account={username:fields.username,password:fields.password}
  const route=helloOptions()
  if(proxy.useProxy&&checkedTransfer.value&&!outboundSupported.value)throw new Error('当前执行端不支持校验传输使用代理。')
  const viaExecutor=Boolean(hello.value)||proxy.useProxy&&(outboundSupported.value||proxyType.value==='socks5')
  const data=viaExecutor
    ? await post('/service/util/loginUploadPeer',{host:new URL(url).host,...account,queryCapabilities,...proxyOptions(),...route})
    : await post(url+'/login',account,{})
  if(data.loginStatus!=='success'||!data.Token)throw new Error(data.reason || '远端服务器登录失败，请检查用户名和密码')
  const headers={username:account.username,Token:String(data.Token)}
  const remote=queryCapabilities?(viaExecutor?parseCapabilities(data.capabilities):await capabilities(url,headers)):undefined
  return {headers,remote}
}
watch(pull,()=>{
  peerProtocol.value='http';grpcPort.value=undefined;conflict.value='error'
  fields.password='';error.value='';notice.value=''
  profiles.value=pull.value?local.value:legacy
})
watch(()=>[peerProtocol.value,grpcPort.value,fields.host,fields.dest,fields.username,fields.source,paths.value,keepTree.value,basePath.value],()=>{conflict.value='error'})
watch(()=>[peerProtocol.value,fields.host,fields.username,fields.password,proxy.useProxy,proxyType.value,proxy.proxy.hostname,proxy.proxy.port,proxyUsername.value,proxyPassword.value,hello.value,customHello.value],()=>{
  profiles.value=checkedTransfer.value?local.value:peerProtocol.value==='java'?javaProfiles.value:legacy
  probeVersion++;probing.value=false;notice.value=''
})
function verifiedProfile(remote:Awaited<ReturnType<typeof capabilities>>){
  if(!remote?.uploadArchive)throw new Error('无法确认目标支持校验上传。请检查目标版本和权限，使用原 Java 版时请手动选择「HTTPS（原 Java 版）」。')
  return remote
}
async function probe(){
  const version=++probeVersion
  probing.value=true;error.value=''
  try{
    if(proxy.useProxy&&!outboundSupported.value&&checkedTransfer.value)throw new Error('当前执行端不支持此代理设置。')
    const {remote}=await credentials(true)
    if(version!==probeVersion)return
    const matches:Profile[]=[]
    const verified=peerProtocol.value==='verified'
    if(verified)verifiedProfile(remote)
    if(preserveLinks.value){
      const features=remote?.archiveLinks
      const allowed=linkMethods(features,props.upload)
      if(!allowed.length||props.upload&&copyLinks.value&&!features?.copyFallback)throw new Error('远端不支持所选链接策略。')
    }
    if(remote&&(pull.value?remote.downloadArchive:verified||remote.batchUploadArchive))for(const p of local.value){
      const r=remote.download.find(r=>r.method===p.method&&r.codec===p.codec)
      if(!r||preserveLinks.value&&!linkMethods(remote.archiveLinks,props.upload).includes(p.method))continue
      const minLevel=Math.max(p.minLevel,r.minLevel),maxLevel=Math.min(p.maxLevel,r.maxLevel)
      if(minLevel<=maxLevel)matches.push({...p,minLevel,maxLevel,defaultLevel:Math.min(maxLevel,Math.max(minLevel,p.defaultLevel))})
    }
    if(pull.value&&!matches.length)throw new Error('未能确认远端支持归档下载和所选压缩格式，请检查版本与权限。')
    if(verified&&!matches.length)throw new Error('未找到双方都支持的压缩配置。')
    profiles.value=matches.length?matches:legacy
    notice.value=matches.length?'已加载双方支持的压缩格式':'使用旧版服务器压缩选项'
  }catch(e){if(version===probeVersion)error.value=message(e)}
  finally{if(version===probeVersion)probing.value=false}
}
function message(e:unknown){return e instanceof Error?e.message:'无法完成请求'}
defineExpose({busy})
function disconnect(){clearTimeout(timer);if(socket){socket.onclose=null;socket.onmessage=null;socket.onopen=null;socket.close();socket=undefined}}
function finish(){busy.value=false;stopping.value=false;disconnect()}
function sources(){
  return fields.source.replace(/"\s*"/g,'";"').split(/[;\r\n]+/).map(v=>v.trim().replace(/^"(.*)"$/,'$1')).filter(Boolean)
}
const compareContent=ref(false),contentSupported=ref(false)
const canCompare=computed(()=>contentSupported.value&&preflight.value&&background.value&&comparing.value&&
  checkedTransfer.value&&!preserveLinks.value&&(outboundSupported.value||!proxy.useProxy))
const resumeEnabled=ref(false),resumeArchive=ref(false),previousTask=ref('')
const estimateSupported=ref(false),deltaSupported=ref(false),incremental=ref<'off'|'file'|'block'>('off'),incrementalMethods=ref<string[]>([])
const canIncrement=computed(()=>background.value&&checkedTransfer.value&&comparing.value&&!preserveLinks.value&&
  (!pull.value||!digest.value)&&(outboundSupported.value||!proxy.useProxy)&&incrementalMethods.value.includes(archive.value.method))
const canDelta=computed(()=>canIncrement.value&&deltaSupported.value&&conflict.value==='overwrite-if-different')
watch([canIncrement,canDelta],([enabled,blocks])=>{
  if(!enabled||(!blocks&&incremental.value==='block'))incremental.value='off'
})
watch(canCompare,enabled=>{if(!enabled)compareContent.value=false})
watch([fields,archive,keepTree,paths,basePath,peerProtocol,grpcPort,pull,conflict,preserveLinks,copyLinks,digest,proxy,proxyType,hello,customHello,proxyUsername,proxyPassword,compareContent,incremental,resumeArchive,previousTask],check.reset,{deep:true})
async function submitBackground(inspect=false){
  try{
    const skip=conflict.value==='skip'
    const key=conflict.value==='skip-identical'?'skipIdenticalDestination':
      conflict.value==='overwrite-if-different'?'overwriteIfDifferentDestination':skip?'skipExistingDestination':'destination'
    const reduce=incremental.value!=='off'&&canIncrement.value
    if(inspect&&reduce&&!estimateSupported.value)throw new Error('当前网盘不支持增量预检，请先升级服务端。')
    const delta=reduce&&incremental.value==='block'
    if(delta&&!canDelta.value)throw new Error('当前设置不支持块级增量传输。')
    const resume=reduce&&resumeEnabled.value&&resumeArchive.value
    const previous=previousTask.value.trim()
    if(resume&&previous&&!/^[0-9a-f]{32}$/.test(previous))throw new Error('请填写原任务的 32 位任务 ID。')
    const input:Record<string,unknown>=resume
      ?{resumeDestination:{directory:fields.dest,policy:conflict.value,delta,previousTask:previous}}:reduce
      ?{[delta?'deltaDestination':'incrementalDestination']:{directory:fields.dest,policy:conflict.value}}:{[key]:fields.dest}
    if(!inspect&&canLimit.value&&rate.value!==undefined){
      if(!Number.isSafeInteger(rate.value))throw new Error('请填写有效的传输限速。')
      input.limitBytesPerSecond=rate.value
    }
    if(naming.value){
      const label=taskName(name.value)
      if(label===undefined)throw new Error('请使用不超过 64 个字符的单行任务名称。')
      if(label)input.displayName=label
    }
    if(proxy.useProxy)input.proxy={type:proxyType.value,host:proxy.proxy.hostname,port:Number(proxy.proxy.port),
      ...(proxyType.value==='socks5'&&proxyUsername.value?{username:proxyUsername.value,password:proxyPassword.value}:{})}
    if(hello.value||checkedTransfer.value&&proxy.useProxy){
      if(!outboundSupported.value)throw new Error('当前执行端不支持所选网络设置。')
      input.outbound={...helloOptions(),...(input.proxy?{proxy:input.proxy}:{})}
      delete input.proxy
    }
    if(props.upload){
      const url=new URL(origin())
      const verified=peerProtocol.value==='verified'
      const target=peerProtocol.value==='grpc'
        ?{grpcTarget:{host:url.hostname,port:grpcPort.value,confirmed:confirmed.value}}
        :verified?{verifiedHttpsTarget:{host:url.hostname,port:Number(url.port||443),confirmed:confirmed.value}}
        :{host:fields.host.trim(),...(peerProtocol.value==='java'?{javaCompatible:true}:{})}
      const selection=archiveSelection(treeMode.value?selectedPaths.value:sources(),treeMode.value?basePath.value:undefined)
      const {headers,remote}=inspect&&(peerProtocol.value==='java'||proxy.useProxy&&!checkedTransfer.value)
        ?{headers:{username:fields.username,Token:''},remote:undefined}
        :await credentials(verified&&!inspect)
      if(page.signal.aborted)return
      if(verified&&!inspect){
        const {method,codec,level}=archive.value
        const policy=remote?.archiveConflicts
        const plan=remote?.archiveIncremental
        const blocks=remote?.archiveDelta
        if(resume&&!remote?.archiveResume?.upload)throw new Error('目标网盘未开启归档续传。')
        if(delta&&(blocks?.version!==1||blocks.incrementalVersion!==2||!blocks.upload))
          throw new Error('目标网盘不支持块级增量传输。')
        if(reduce&&(plan?.version!==1||!plan.upload||plan.algorithm!=='sha256'||!plan.methods?.includes(method)))
          throw new Error('目标网盘不支持所选格式的文件级增量传输。')
        if(comparing.value&&(policy?.version!==1||
          (conflict.value==='skip-identical'?policy.skipIdentical:policy.overwriteIfDifferent)!==true))
          throw new Error('目标网盘不支持所选的内容比较策略。')
        if(skip&&(remote?.archiveConflicts?.version!==1||remote.archiveConflicts.skipExisting!==true))
          throw new Error('目标网盘不支持跳过已有文件。')
        if(preserveLinks.value&&(!linkMethods(remote?.archiveLinks,true).includes(method)||copyLinks.value&&!remote?.archiveLinks?.copyFallback))
          throw new Error('目标未开启链接恢复或不支持所选链接策略。')
        if(!verifiedProfile(remote).download.some(p=>p.method===method&&p.codec===codec&&p.minLevel<=level&&level<=p.maxLevel))
          throw new Error('目标不支持所选压缩配置，请重新检测双方支持的压缩格式。')
      }
      Object.assign(input,target,{username:headers.username,token:headers.Token,...selection,...archive.value,...linkOptions()})
    }else if(pull.value){
      const url=new URL(origin())
      const selected=selectedPaths.value
      if(!selected.length)throw new Error('请填写远端文件或目录的绝对路径。')
      const {headers}=await credentials()
      if(page.signal.aborted)return
      input.peerArchive={host:url.hostname,protocol:peerProtocol.value,
        port:peerProtocol.value==='grpc'?grpcPort.value:Number(url.port||443),
        username:headers.username,token:headers.Token,...archiveSelection(selected,treeMode.value?basePath.value:undefined),...archive.value,
        ...linkOptions(),confirmed:confirmed.value,...(digest.value?{sha256:digest.value}:{})}
    }else input.source=fields.source.trim()
    if(inspect){
      busy.value=false
      if(!reduce&&canCompare.value&&compareContent.value)input.compareContent=true
      await check.inspect(props.upload?'upload':'extract',input)
      return
    }
    const task=await startTask(kind,input,page.signal)
    if(page.signal.aborted)return
    tasks.value?.follow(task)
    name.value=''
    fields.password=proxyPassword.value=''
    // Credential changes clear earlier capability messages.
    await nextTick()
    notice.value='服务器已受理，可离开页面并在后台任务中查看进度。'
  }catch(e){if(!page.signal.aborted)error.value=message(e)}
  finally{busy.value=false}
}
async function submit(id:number, run:number){
  try{
    const body:Record<string,unknown>={sessionID:id,...proxyOptions()}
    if(props.upload){
      const {headers}=await credentials()
      if(generation!==run)return
      const paths=sources()
      Object.assign(body,{host:encode(fields.host.trim()),username:encode(headers.username),token:encode(headers.Token),
        sourcePath:encode(JSON.stringify(paths)),targetPath:encode(fields.dest),...archive.value})
    }else Object.assign(body,{URL:encode(fields.source),outPath:encode(fields.dest)})
    phase.value='传输中';started.value=true
    const result=await post('/service/util/'+tool,body)
    if(generation!==run)return
    if(result.status==='fail')throw new Error('传输失败：'+result.reason)
    phase.value=result.status==='stop succeed'||stopping.value?'已停止':result.status==='succeed'?'已完成':String(result.status)
  }catch(e){if(generation===run){phase.value='传输失败';error.value=message(e)}}
  finally{if(generation===run)finish()}
}
async function connect(run:number){
  try{
    const caps=await capabilities()
    if(generation!==run||!busy.value)return
    if(caps?.websocketAuth)await post('/service/websocket/ticket', {})
    if (generation!==run || !busy.value) return
    const channel=new SockJS(location.origin+'/webSocket/'+tool)
    socket=channel
    channel.onopen=()=>{if(session.value!==undefined){channel.send(JSON.stringify({id:session.value}));phase.value='传输中'}}
    channel.onmessage=e=>{
      let data
      try{data=JSON.parse(e.data)}catch{return}
      if(!data||typeof data!=='object')return
      if(session.value===undefined && typeof data.currentId==='number'){session.value=data.currentId;void submit(data.currentId,run)}
      if(typeof data.id==='number'&&data.id<(stats.value.id??0))return
      Object.assign(stats.value,data)
    }
    channel.onclose=()=>{
      if(!busy.value||run!==generation)return
      if(session.value===undefined){error.value='无法建立进度连接';phase.value='连接失败';finish();return}
      phase.value='正在恢复进度连接';timer=window.setTimeout(()=>connect(run),750)
    }
  }catch(e){error.value=message(e);phase.value='连接失败';finish()}
}
function start(inspect=false){
  if(busy.value||check.running.value)return
  if(inspect&&(!background.value||!preflight.value))return
  check.reset()
  error.value='';notice.value=''
  if(peerProtocol.value==='grpc'){
    if(!background.value||!grpcSupported.value||(!outboundSupported.value&&proxy.useProxy)){error.value='执行端不支持此 gRPC 连接方式。';return}
    const port=grpcPort.value
    if(!port||!Number.isInteger(port)||port<1||port>65535){error.value='请填写有效的目标 gRPC 端口。';return}
  }
  if(peerProtocol.value==='verified'&&(!verifiedSupported.value||proxy.useProxy&&!outboundSupported.value)){
    error.value='当前执行端不支持此校验上传配置。';return
  }
  if(preserveLinks.value&&(!canPreserve.value||!methods.value.includes(archive.value.method))){
    error.value='请使用支持链接的 tar 格式和校验传输。';return
  }
  if(treeMode.value){
    if(!treeSupported.value||!checkedTransfer.value){error.value='请切换到校验上传或 gRPC，或取消保留目录结构。';return}
    if(!basePath.value||!selectedPaths.value.length||selectedPaths.value.length>10000){
      error.value='请指定源端基目录并选择 1 至 10,000 项。';return
    }
    if([basePath.value,...selectedPaths.value].some(path=>path.split(/[\\/]/).includes('..'))){
      error.value='基目录和源路径不能包含上级跳转。';return
    }
  }
  if((conflict.value==='skip'||comparing.value)&&(!background.value||!skipSupported.value||!checkedTransfer.value||preserveLinks.value)){
    error.value='跳过同名文件需要校验传输，并且不能保留链接。';return
  }
  if(!inspect&&(confirmed.value||conflict.value==='overwrite-if-different')&&checkedTransfer.value&&
    !window.confirm((confirmed.value?'允许覆盖 ':'仅在内容不同时覆盖 ')+(pull.value?'当前网盘':fields.host)+' 的 '+fields.dest+' 下的同名文件？'))return
  if(proxy.useProxy&&(!proxy.proxy.hostname.trim()||!Number.isInteger(proxy.proxy.port)||proxy.proxy.port<1||proxy.proxy.port>65535)){
    error.value='请在传输设置中填写代理地址和有效端口';return
  }
  try{proxyOptions();helloOptions()}catch(e){error.value=message(e);return}
  busy.value=true;started.value=false;session.value=undefined;stats.value={};phase.value='正在建立连接'
  if(background.value)void submitBackground(inspect)
  else connect(++generation)
}
async function stop(){
  if(!started.value||stopping.value)return
  const run=generation
  stopping.value=true
  try{
    const data=await post('/service/util/stopTransfer',{sessionID:session.value,type:props.upload?'batchUploadCompressedFiles':'transferCompressedFiles'})
    if(data.status!=='succeed')throw new Error(data.reason||'停止传输失败')
  }catch(e){if(run===generation&&busy.value){error.value=message(e);stopping.value=false}}
}
onMounted(async()=>{
  const info=await capabilities()
  if(page.signal.aborted)return
  outboundSupported.value=(info?.outboundVersion??0)>=1
  socksSupported.value=info?.socks5Proxy===true
  canPull.value=!props.upload&&info?.transferTasks===true&&info.backgroundExtraction===true&&info.backgroundArchivePull===true
  grpcSupported.value=(props.upload?info?.backgroundGrpcUpload:info?.backgroundGrpcPull)===true
  verifiedSupported.value=props.upload&&info?.transferTasks===true&&info.backgroundBatchUpload===true&&info.backgroundVerifiedHttpsUpload===true
  if(info&&(canPull.value||props.upload&&(info.batchUploadArchive||grpcSupported.value||verifiedSupported.value)))local.value=info.download
  if(verifiedSupported.value)peerProtocol.value='verified'
  const blocks=info?.archiveDelta
  resumeEnabled.value=info?.archiveResume?.version===1&&info.archiveResume.peer===true
  estimateSupported.value=info?.deltaPreflight?.version===1&&info.deltaPreflight.archivePeer===true
  deltaSupported.value=blocks?.version===1&&blocks.incrementalVersion===2&&blocks.strongAlgorithm==='sha256'&&
    blocks.weakAlgorithm==='rollsum32'&&(props.upload?blocks.backgroundPush:blocks.backgroundPull)===true
  const plan=info?.archiveIncremental
  incrementalMethods.value=plan?.version===1&&plan.algorithm==='sha256'&&Array.isArray(plan.methods)&&
    (props.upload?plan.backgroundPush:plan.backgroundPull)===true?plan.methods:[]
  const policy=info?.archiveConflicts
  skipSupported.value=policy?.version===1&&policy.skipExisting===true&&
    (props.upload?policy.backgroundPush:policy.backgroundPull)===true
  identicalSupported.value=skipSupported.value&&policy?.skipIdentical===true
  differentSupported.value=skipSupported.value&&policy?.overwriteIfDifferent===true
  const caps=info?.archivePreflight
  contentSupported.value=caps?.contentVersion===1&&caps.contentPeer===true&&caps.contentAlgorithm==='sha256'
  integrity.value=info?.integrityVerification
  check.configure(info?.archivePreflight)
  preflight.value=info?.archivePreflight?.version===1&&info.archivePreflight.peer
  background.value=info?.transferTasks===true&&
    (props.upload?info.backgroundBatchUpload:info.backgroundExtraction)===true
  methods.value=linkMethods(info?.backgroundArchiveLinks,!props.upload)
  const tree=info?.backgroundArchiveTree
  treeSupported.value=background.value&&tree?.version===1&&tree.maxSelections>=10000&&tree.maxRequestBytes>=1024*1024
  rateControl.value=background.value&&info?.transferLimits?.version===1&&info.transferLimits.taskRate
  naming.value=background.value&&info?.taskNaming?.version===1&&info.taskNaming.rename
  emit('tasks',info?.transferTasks===true)
  checking.value=false
})
onBeforeUnmount(()=>{page.abort();generation++;probeVersion++;busy.value=false;disconnect()})
</script>
<template>
<div class="heading"><h1>{{ upload?'批量上传':'下载并解压' }}</h1></div>
<div class="transfer-layout"><div style="min-width:0"><form class="card transfer-form" @submit.prevent="start()"><fieldset :disabled="busy">
<div class="options" v-if="canPull">
  <label>来源类型<select v-model="pull">
    <option :value="false">HTTP(S) 直链或本机归档</option>
    <option :value="true">远端网盘</option>
  </select></label>
</div>
<template v-if="upload||pull"><h2>{{ pull?'远端网盘':'目标服务器' }}</h2>
<p v-if="pull" class="hint">使用 HTTPS 登录源网盘。当前网盘会使用源账号的令牌直接下载并解包，请仅向可信网盘提交任务。</p>
<label class="float"><input v-model="fields.host" placeholder="请输入主机地址和端口" required><span>主机地址</span></label>
<div class="pair"><label class="float"><input v-model="fields.username" autocomplete="username" placeholder="请输入用户名" required><span>用户名</span></label>
<label class="float"><input v-model="fields.password" type="password" autocomplete="current-password" placeholder="请输入密码" required><span>密码</span></label></div></template>
<div v-if="(upload||pull)&&background" class="options peer">
  <label>服务器间传输协议<select v-model="peerProtocol">
    <option v-if="verifiedSupported" value="verified">HTTPS（完整性校验，推荐）</option>
    <option value="http">{{ pull?'HTTPS（TLS）':'HTTPS（兼容模式，自动检测）' }}</option>
    <option v-if="upload&&javaProfiles.length" value="java">HTTPS（原 Java 版）</option>
    <option value="grpc" :disabled="!grpcSupported||(!outboundSupported&&proxy.useProxy)">gRPC（TLS）</option>
  </select></label>
  <template v-if="peerProtocol==='grpc'">
    <label class="float"><input v-model.number="grpcPort" type="number" min="1" max="65535" required placeholder="请输入目标 gRPC 端口"><span>{{ pull?'源网盘 gRPC 端口':'目标 gRPC 端口' }}</span></label>
    <p>上方主机地址用于 HTTPS 登录。执行端会在传输前通过 gRPC 核对压缩格式和级别。</p>
  </template>
  <template v-else-if="peerProtocol==='verified'">
    <p v-if="proxy.useProxy&&!outboundSupported">已保存代理设置。请在传输设置中关闭代理，或手动选择兼容模式。</p>
    <p v-else>通过 HTTPS 传输，校验归档 SHA-256 后发布文件。目标为原 Java 版时请选择「HTTPS（原 Java 版）」。</p>
  </template>
  <template v-else-if="peerProtocol==='java'">
    <p>仅用于原 Java 版网盘。登录后直接上传，跳过压缩能力检测，可能覆盖同名文件。原 Java 版不提供归档校验回执。</p>
  </template>
  <template v-else-if="!pull">
    <p>HTTPS 上传可能覆盖目标目录中的同名文件。</p>
    <p v-if="!grpcSupported">当前发送服务器不支持 gRPC 后台上传。</p>
    <p v-else-if="proxy.useProxy&&!outboundSupported">如需使用 gRPC，请先在传输设置中关闭代理。</p>
  </template>
  <div v-if="checkedTransfer" role="radiogroup" aria-label="同名文件处理">
    <label><input v-model="conflict" type="radio" value="error"> 遇到同名文件时停止</label>
    <label><input v-model="conflict" type="radio" value="overwrite"> 允许覆盖目标目录中的同名文件</label>
    <label v-if="skipSupported"><input v-model="conflict" type="radio" value="skip" :disabled="preserveLinks"> 跳过已有的同名普通文件</label>
    <label v-if="identicalSupported"><input v-model="conflict" type="radio" value="skip-identical" :disabled="preserveLinks"> 内容相同则跳过，不同则停止</label>
    <label v-if="differentSupported"><input v-model="conflict" type="radio" value="overwrite-if-different" :disabled="preserveLinks"> 内容相同则跳过，不同则覆盖</label>
    <fieldset v-if="canIncrement" :disabled="busy||check.running.value">
      <legend>增量传输</legend>
      <label><input v-model="incremental" type="radio" value="off">关闭增量传输</label>
      <label><input v-model="incremental" type="radio" value="file">文件级增量传输（跳过内容相同的文件）</label>
      <label v-if="canDelta"><input v-model="incremental" type="radio" value="block">块级增量传输（适合大型文件局部修改）</label>
    </fieldset>
    <fieldset v-if="resumeEnabled&&canIncrement&&incremental!=='off'" :disabled="busy||check.running.value">
      <legend>归档续传</legend>
      <label><input v-model="resumeArchive" type="checkbox">保留完整文件检查点</label>
      <template v-if="resumeArchive">
        <label>上次任务 ID <input v-model.trim="previousTask" maxlength="32" placeholder="新任务留空"></label>
        <small>停止后暂存完整文件 24 小时。继续时使用原路径、格式及冲突策略，填写上次任务 ID 并重新登录对端。未传完的单个文件从头传。</small>
      </template>
    </fieldset>
    <small v-if="incremental==='block'">读取两端文件，复用目标端的相同数据块。目标端需有空间重建完整文件。收益不足时发送整个文件，对端不支持时停止。</small>
    <small v-else-if="incremental==='file'">正式传输会重新比对同名文件的大小和 SHA-256。只发送新增或需要覆盖的完整文件，保留空目录和目标端额外文件。对端不支持时停止。</small>
    <small v-else-if="comparing">目标端逐字节比较同名普通文件。内容相同时保留原文件，仍需传输完整归档。</small>
    <small v-if="canIncrement&&incremental!=='off'">增量预检会读取文件并交换摘要或签名，正式传输时重新计算。预检不会发送文件正文或写入目标。</small>
    <template v-else-if="canCompare">
      <label><input type="checkbox" v-model="compareContent" :disabled="busy||check.running.value">预检时比较文件内容（SHA-256）</label>
      <small>两端会读取同大小的非空同名文件并交换摘要。大文件可能耗时较长，预检不会写入目标。</small>
    </template>
    <small v-if="skipSupported&&preserveLinks">保留链接时无法跳过同名文件。</small>
    <small v-if="conflict==='skip'">仅按路径判断，不比较文件内容。仍会传输和校验完整归档。</small>
  </div>
</div>
<h2>{{ upload?'文件路径':'下载来源' }}</h2>
<div v-if="treeSupported&&(upload||pull)" class="tree-choice">
  <label><input v-model="keepTree" type="checkbox" :disabled="!checkedTransfer&&!keepTree"> 保留目录结构</label>
  <small v-if="!checkedTransfer">请选择 HTTPS 校验上传或 gRPC。兼容模式不支持保留相对路径。</small>
  <template v-if="keepTree">
    <label class="paths">{{ pull?'远端网盘基目录':'源服务器基目录' }}
      <input v-model.trim="basePath" placeholder="输入源端的绝对目录" required>
    </label>
    <small>每行填写一个源路径，可包含分号。选中目录会传输其中全部可归档内容。</small>
  </template>
</div>
<label v-if="pull||treeMode" class="paths">{{ pull?'远端文件及目录':'源文件及目录' }}
  <textarea v-model="paths" rows="4" placeholder="每行输入一个绝对路径" required></textarea>
</label>
<label v-else class="float"><input v-model="fields.source" :placeholder="upload?'输入源路径，多个路径用分号分隔':'输入下载链接或本地压缩包路径'" required><span>{{ upload?'上传路径':'下载链接' }}</span></label>
<div v-if="treeMode&&selectedPaths.length&&basePath" class="tree-preview">
  <template v-if="treeNames.length">
    <strong>目标目录内的相对路径</strong>
    <ul><li v-for="(item,index) in treeNames" :key="index">{{ item }}</li></ul>
    <span v-if="selectedPaths.length>treeNames.length">另有 {{ selectedPaths.length-treeNames.length }} 项</span>
  </template>
  <span v-else>无法预览，请核对路径是否位于基目录内。最终路径由源网盘校验。</span>
</div>
<label class="float"><input v-model="fields.dest" placeholder="输入服务器上的保存路径" required><span>保存路径</span></label>
<template v-if="naming">
  <label class="float"><input v-model="name" autocomplete="off" placeholder="任务名称（可选）" aria-describedby="nameHint"><span>任务名称（可选）</span></label>
  <small id="nameHint" class="hint">同一账号的其他设备可见，请勿填写密码或令牌。{{ [...(taskName(name)??name)].length }} / 64</small>
</template>
<details><summary>传输设置</summary><div class="options">
<RateInput v-if="rateControl" v-show="canLimit" v-model="rate" :resume="!!previousTask"/>
<label v-if="canPreserve||preserveLinks"><input type="checkbox" v-model="preserveLinks"> 保留文件软链接和硬链接</label>
<small v-if="preserveLinks&&!canPreserve" role="alert">当前传输方式或压缩配置不支持链接，请更换设置或取消保留。</small>
<template v-if="preserveLinks&&canPreserve">
  <small>请一并选择链接目标。仅支持 tar 系列，接收端须开启链接恢复。</small>
  <label><input type="checkbox" v-model="copyLinks"> 接收端无法创建链接时允许复制文件</label>
  <small v-if="copyLinks">复制会额外占用磁盘空间。完成后可在任务详情中核对。</small>
</template>
<template v-if="upload||pull"><button v-if="local.length&&peerProtocol!=='grpc'&&peerProtocol!=='java'" type="button" :disabled="probing" @click="probe">{{ probing?'正在检测…':'检测双方支持的压缩格式' }}</button><ArchiveOptions :profiles="preserveLinks&&linked.length?linked:profiles" :storage-key="(pull?'archivePullProfile':'uploadProfile')+(preserveLinks?'Links':'')" @change="archive=$event"/></template>
<label v-if="pull">归档 SHA-256（可选）<input v-model.trim="digest" pattern="[a-fA-F0-9]{64}" placeholder="64 位十六进制摘要"></label>
<template v-if="!pull||outboundSupported||proxy.useProxy"><label><input v-model="proxy.useProxy" type="checkbox" :disabled="!outboundSupported&&checkedTransfer&&!proxy.useProxy"> 使用代理</label><template v-if="proxy.useProxy"><label>代理协议<select v-model="proxyType"><option value="http">HTTP</option><option value="socks5" :disabled="!socksSupported">SOCKS5</option></select></label><div class="pair"><label>代理主机<input v-model.trim="proxy.proxy.hostname" required></label><label>端口<input type="number" v-model.number="proxy.proxy.port" min="1" max="65535" required></label></div><div v-if="proxyType==='socks5'" class="pair"><label>代理用户名（可选）<input v-model="proxyUsername" autocomplete="off" :required="!!proxyPassword"></label><label>代理密码<input type="password" v-model="proxyPassword" autocomplete="off" :required="!!proxyUsername"></label></div></template></template>
<template v-if="outboundSupported">
  <label>TLS 握手分段<select v-model="hello">
    <option value="">使用服务器默认设置</option><option value="0">关闭</option>
    <option v-for="size in [64,128,256,512]" :key="size" :value="String(size)">{{size}} 字节</option>
    <option value="custom">自定义</option>
  </select></label>
  <label v-if="hello==='custom'">每条记录的正文上限（字节）<input v-model.number="customHello" type="number" min="64" max="16384" required></label>
  <small v-if="(upload||pull)&&(hello||proxy.useProxy)">将由当前网盘使用所选网络设置登录对端。对端密码会发送给当前网盘，请确认信任该服务器。</small>
</template>
</div></details>
<p v-if="notice" role="status">{{ notice }}</p><button v-if="preflight&&background" type="button" :disabled="probing||checking||check.running.value" @click="start(true)">归档预检</button>
<button class="primary start" :disabled="check.running.value||probing||checking||(treeMode&&!checkedTransfer)||(preserveLinks&&!canPreserve)">{{ upload?'开始上传':'开始下载' }}</button></fieldset></form>
<IntegrityPanel :support="integrity" :host="upload||pull?fields.host:undefined" :account="fields.username"
  :port="peerProtocol==='grpc'?grpcPort:undefined" :network="()=>({...proxyOptions(),...helloOptions()})"
  :source="upload&&sources().length===1?sources()[0]:undefined"/>
<PreflightResult :check="check" :disabled="busy||probing||checking||!preflight||!background" @retry="start(true)"/>
<p v-if="background&&error" role="alert">{{ error }}</p>
</div>
<TransferTasks v-if="background" ref="tasks" :kind="kind"/>
<section v-else class="card statuscard" aria-live="polite"><h2>任务状态</h2><strong class="phase">{{ phase }}</strong><progress v-if="busy||started" :value="stats.percent" max="1"></progress><dl>
<dt>当前文件</dt><dd>{{ stats.currentFile || '—' }}</dd><dt>文件大小</dt><dd>{{ stats.size===undefined?'—':bytes(stats.size) }}</dd><dt>传输速度</dt><dd>{{ stats.speed===undefined?'—':bytes(stats.speed)+'/s' }}</dd>
<dt>已处理文件</dt><dd>{{ stats.id??0 }}<template v-if="stats.fileTotalNum!==undefined"> / {{ stats.fileTotalNum }}</template></dd>
<template v-if="upload && (stats.receivedId??stats.remoteId)!==undefined"><dt>已接收</dt><dd>{{ stats.receivedId??stats.remoteId }}</dd></template></dl>
<button v-if="busy && started" :disabled="stopping" @click="stop">{{ stopping?'正在停止…':'停止传输' }}</button><p v-if="error" role="alert">{{ error }}</p></section></div>
</template>

<style scoped>
.tree-choice,.tree-preview{display:grid;gap:8px;background:#eff6ff;color:#155c99;padding:12px;border-radius:8px;font-size:14px;overflow-wrap:anywhere}
.tree-choice>label:first-child{display:flex;gap:6px;align-items:center;min-height:32px;cursor:pointer}
.tree-choice>label:first-child:hover{color:#083e79}
.tree-choice input:focus-visible{outline:2px solid #287dd8;outline-offset:2px}
.tree-preview ul{margin:0;max-height:12em;overflow:auto;padding-left:20px}
.paths{display:grid;gap:8px;color:#415f7c;font-size:14px}
.paths textarea{resize:vertical;min-width:0;box-sizing:border-box;width:100%;font:inherit;padding:12px;border:1px solid #b8cde4;border-radius:8px;color:#173453}
.paths textarea:focus{outline:2px solid #287dd8;outline-offset:1px}
.hint{color:#415f7c;line-height:1.6;font-size:14px}
.peer{padding:14px 16px;background:#f1f7ff;border-radius:10px;margin-top:16px}
.peer p{color:#415f7c;font-size:14px;line-height:1.6;margin:4px 0}
</style>
