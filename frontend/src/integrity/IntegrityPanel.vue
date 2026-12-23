<script setup lang="ts">
import {computed,onBeforeUnmount,ref,watch} from 'vue'
import {auth,bytes} from '../toolApi'
import {checked,observe,open,phases,request,supported,type IntegritySupport,type Progress,type Report} from './integrityApi'
import IntegrityReport from './IntegrityReport.vue'

const props=defineProps<{support?:IntegritySupport;source?:string;folder?:boolean;host?:string;account?:string;port?:number;
  network?:()=>Record<string,unknown>}>()
const expanded=ref(false),mode=ref<'local'|'checksum'|'peer'>('local')
const source=ref(''),destination=ref(''),sha=ref(''),host=ref(''),account=ref(''),password=ref('')
const grpc=ref(false),port=ref<number>(),strict=ref(true),ignore=ref(false)
const running=ref(false),stopping=ref(false),error=ref(''),notice=ref('')
const progress=ref<Progress>(),report=ref<Report>(),speed=ref(0),eta=ref(0)
const phase=computed(()=>progress.value?phases[progress.value.phase]:'准备核验')
let active:AbortController|undefined,id='',started=0
function fill(){
  if(running.value)return
  mode.value=props.host&&props.support?.peer?'peer':'local'
  source.value=props.source||''
  destination.value=sha.value=password.value=''
  host.value=props.host||''
  account.value=props.account||''
  port.value=props.port
  grpc.value=!!props.port
  report.value=undefined
  error.value=notice.value=''
}
watch(expanded,v=>{if(v)fill();else password.value=''})
watch([source,destination,mode,sha,host,account,port,grpc,strict,ignore],()=>{
  if(!running.value){report.value=undefined;error.value=notice.value=''}
})
function update(p:Progress){
  progress.value=p
  const elapsed=(performance.now()-started)/1000
  speed.value=(Number(p.sourceHashedBytes)+Number(p.destinationHashedBytes))/Math.max(elapsed,0.1)
  eta.value=p.comparedFiles!=='0'?Math.ceil(elapsed*(Number(p.candidateFiles)/Number(p.comparedFiles)-1)):0
}
async function partner(signal:AbortSignal){
  const address=host.value.trim()
  if(!address||/[/?#@\\]/.test(address))throw new Error('请输入对端主机名和 HTTPS 端口')
  const url=new URL('https://'+address)
  const route=props.network?.()??{}
  const via=route.proxyHostName!==undefined||route.tlsHelloRecordBytes!==undefined
  const user={username:account.value,password:password.value}
  password.value=''
  const res=await fetch(via?'/service/util/loginUploadPeer':url.origin+'/login',{
    method:'POST',headers:{...(via?auth():{}),'Content-Type':'application/json'},
    body:JSON.stringify(via?{host:url.host,...user,queryCapabilities:false,...route}:user),
    signal:AbortSignal.any([signal,AbortSignal.timeout(30000)]),redirect:'error',cache:'no-store'})
  if(!res.ok)throw new Error('对端登录失败')
  const data=await res.json()
  if(data?.loginStatus!=='success'||!data.Token)throw new Error('对端登录失败，请检查账号和连接配置')
  const proxy=route.proxyHostName===undefined?undefined:{host:route.proxyHostName,port:route.proxyPort,
    type:route.proxyType||'http',username:route.proxyUsername,password:route.proxyPassword}
  return {address:url.origin,username:user.username,token:data.Token,grpcPort:grpc.value?port.value:0,
    tlsHelloRecordBytes:route.tlsHelloRecordBytes,proxy}
}
async function start(){
  if(running.value)return
  const controller=active=new AbortController(),signal=controller.signal
  running.value=true
  error.value=notice.value=''
  progress.value=report.value=undefined
  speed.value=eta.value=0
  try{
    const options=mode.value==='checksum'?{sha256:sha.value.trim()}:{destination:destination.value,
      ignoreExtra:ignore.value,hardLinks:strict.value?'strict':'content'}
    const peer=mode.value==='peer'?await partner(signal):undefined
    signal.throwIfAborted()
    const reservation=await open()
    id=reservation.verificationId
    if(signal.aborted){void cancelRemote(id,true);return}
    started=performance.now()
    update(reservation)
    observe(id,signal,!!props.support?.progressWebSocket,update)
    const result=checked(await request('run',{verificationId:id,source:source.value,peer,...options},signal))
    if(!signal.aborted)report.value=result
  }catch(e){
    if(!signal.aborted){
      error.value=e instanceof Error?e.message:'核验未完成'
      if(id)void cancelRemote(id,true)
    }
  }finally{
    id=''
    controller.abort()
    active=undefined
    password.value=''
    running.value=false
  }
}
async function cancelRemote(verificationId:string,leaving=false){
  try{
    const p=await request('cancel',{verificationId},AbortSignal.timeout(5000),leaving)
    if(!leaving)notice.value=p.state==='CANCELLED'?'已取消核验':p.state==='COMPLETED'?'核验已完成，未接收报告':'已发送取消请求'
  }catch{if(!leaving)notice.value='本页已停止等待，未能确认服务器取消状态'}
}
async function stop(){
  stopping.value=true
  active?.abort()
  if(id)await cancelRemote(id)
  else notice.value='已取消核验'
  stopping.value=false
}
function leave(){
  if(id)void cancelRemote(id,true)
  active?.abort()
}
window.addEventListener('pagehide',leave)
onBeforeUnmount(()=>{window.removeEventListener('pagehide',leave);leave()})
defineExpose({running})
</script>

<template>
<div class="integrity" v-if="supported(support)">
  <button type="button" :aria-expanded="expanded" :disabled="running" @click="expanded=!expanded">{{ expanded?'收起核验':'完整性核验' }}</button>
  <section v-if="expanded" class="verify-body" aria-label="完整性核验">
    <h3>只读核验 · SHA-256</h3>
    <p>直接比较指定位置的内容。请填写最终路径，目录层级不会自动补齐。核验不会修改文件。</p>
    <form @submit.prevent="start">
      <fieldset :disabled="running||stopping">
        <label>核验方式<select v-model="mode">
          <option value="local">与本网盘另一位置比较</option>
          <option v-if="!folder" value="checksum">与指定 SHA-256 比较</option>
          <option v-if="support?.peer" value="peer">与另一台网盘比较</option>
        </select></label>
        <label>源路径（本网盘）<input required v-model="source" placeholder="文件或目录的绝对路径"></label>
        <template v-if="mode==='peer'">
          <div class="pair"><label>对端主机与 HTTPS 端口<input v-model="host" required placeholder="server:8443"></label>
            <label>核验协议<select v-model="grpc"><option :value="false">HTTPS</option><option :value="true">gRPC</option></select></label>
            <label v-if="grpc">对端 gRPC 端口<input v-model.number="port" type="number" required min="1" max="65535"></label></div>
          <div class="pair"><label>对端账号<input v-model="account" required autocomplete="off"></label>
            <label>对端密码<input v-model="password" type="password" required autocomplete="off"></label></div>
          <small v-if="network">沿用本页代理和握手分段设置。请确认对端地址后再输入密码。</small>
        </template>
        <label v-if="mode==='checksum'">预期 SHA-256<input v-model="sha" required pattern="[a-fA-F0-9]{64}" placeholder="64 位十六进制摘要"></label>
        <template v-else>
          <label>目标路径（{{ mode==='peer'?'对端网盘':'本网盘' }}）<input v-model="destination" required placeholder="实际文件或目录的绝对路径"></label>
          <div class="toggles">
            <label><input type="checkbox" v-model="strict"> 检查硬链接关系</label>
            <label><input type="checkbox" v-model="ignore"> 忽略目标多余项</label>
          </div>
        </template>
        <button class="primary">{{ report?'重新核验':'开始核验' }}</button>
      </fieldset>
    </form>
    <div v-if="running" role="status">
      <p>{{ phase }}</p>
      <template v-if="progress">
        <p>已扫描源端 {{ progress.sourceEntries }} 项 · 目标端 {{ progress.destinationEntries }} 项</p>
        <p>源端读取 {{ bytes(Number(progress.sourceHashedBytes)) }} · 目标端读取 {{ bytes(Number(progress.destinationHashedBytes)) }}</p>
        <p>平均核验速度 {{ bytes(speed) }}/s · 差异 {{ progress.differences }} · 无法核验 {{ progress.errors }}</p>
        <template v-if="Number(progress.candidateFiles)">
          <progress :value="Number(progress.comparedFiles)" :max="Number(progress.candidateFiles)" aria-label="文件核验进度"></progress>
          <p>已比较 {{ progress.comparedFiles }} / {{ progress.candidateFiles }} 个文件 <span v-if="eta>0">· 预计剩余 {{ eta }} 秒</span></p>
        </template>
      </template>
      <button type="button" @click="stop" :disabled="stopping">取消核验</button>
    </div>
    <p v-if="error" role="alert">{{ error }}</p>
    <p v-if="notice" role="status">{{ notice }}</p>
    <IntegrityReport v-if="report" :report="report"/>
  </section>
</div>
</template>

<style scoped>
.integrity{margin:12px 0;min-width:0}
.verify-body{margin-top:10px;padding:16px;border:1px solid #c8dff5;border-radius:12px;background:#fff;color:#193951}
h3{margin:0;color:#165a9b}
p,small{color:#415f7c;overflow-wrap:anywhere}
[role=alert]{color:#a62e2e}
label{display:grid;gap:5px;min-width:0}
input:not([type=checkbox]),select,progress{width:100%;min-width:0}
.toggles{display:flex;gap:10px 18px;flex-wrap:wrap}
.toggles label{display:flex;align-items:center}
button.primary{justify-self:start}
@media(max-width:660px){.pair{display:grid;grid-template-columns:minmax(0,1fr)}.verify-body{padding:12px}}
</style>
