<script setup lang="ts">
import {onMounted,onBeforeUnmount,reactive,ref,watch} from 'vue'
import ArchiveOptions from './ArchiveOptions.vue'
import {auth,bytes,capabilities,encode,legacy,post,saved,type Profile} from './toolApi'
const props=defineProps<{upload:boolean}>()
const tool=props.upload?'batchUploadFiles':'downloadAndExtract'
const fields=reactive({host:'',username:'',password:'',source:'',dest:''})
const proxy=reactive(saved('proxyOptions',{useProxy:false,proxy:{hostname:'',port:-1}}))
watch(proxy,()=>localStorage.setItem('proxyOptions',JSON.stringify(proxy)))
const profiles=ref<Profile[]>(legacy), local=ref<Profile[]>([]), archive=ref<{method:string;level:number;codec?:string}>({method:'zip',level:9})
const busy=ref(false), stopping=ref(false), started=ref(false), notice=ref(''), error=ref(''), probing=ref(false)
const stats=ref<Record<string,any>>({}), session=ref<number>(), phase=ref('等待开始')
interface Socket {close():void;send(message:string):void;onopen:(()=>void)|null;onclose:(()=>void)|null;onmessage:((e:MessageEvent)=>void)|null}
declare const SockJS:new(url:string)=>Socket
let socket:Socket|undefined, timer:number|undefined, generation=0, probeVersion=0
function origin(){
  if(!fields.host.trim()||/[/?#@\\]/.test(fields.host))throw new Error('请输入目标服务器的主机名和端口')
  return new URL('https://'+fields.host.trim()).origin
}
async function credentials(){
  const data=await post(origin()+'/login',{username:fields.username,password:fields.password},{})
  if(data.loginStatus!=='success'||!data.Token)throw new Error('目标服务器登录失败，请检查用户名和密码')
  return {username:fields.username,Token:String(data.Token)}
}
watch(()=>[fields.host,fields.username,fields.password],()=>{profiles.value=legacy;probeVersion++;probing.value=false;notice.value=''})
async function probe(){
  const version=++probeVersion
  probing.value=true;error.value=''
  try{
    const url=origin(), headers=await credentials(), remote=await capabilities(url,headers)
    if(version!==probeVersion)return
    const matches:Profile[]=[]
    if(remote?.batchUploadArchive)for(const p of local.value){
      const r=remote.download.find(r=>r.method===p.method&&r.codec===p.codec)
      if(!r)continue
      const minLevel=Math.max(p.minLevel,r.minLevel),maxLevel=Math.min(p.maxLevel,r.maxLevel)
      if(minLevel<=maxLevel)matches.push({...p,minLevel,maxLevel,defaultLevel:Math.min(maxLevel,Math.max(minLevel,p.defaultLevel))})
    }
    profiles.value=matches.length?matches:legacy
    notice.value=matches.length?'已加载双方支持的压缩格式':'使用旧版服务器压缩选项'
  }catch(e){if(version===probeVersion)error.value=message(e)}
  finally{if(version===probeVersion)probing.value=false}
}
function message(e:unknown){return e instanceof Error?e.message:'无法完成请求'}
function disconnect(){clearTimeout(timer);if(socket){socket.onclose=null;socket.onmessage=null;socket.onopen=null;socket.close();socket=undefined}}
function finish(){busy.value=false;stopping.value=false;disconnect()}
async function submit(id:number, run:number){
  try{
    const body:Record<string,unknown>={sessionID:id}
    if(proxy.useProxy){body.proxyHostName=proxy.proxy.hostname;body.proxyPort=Number(proxy.proxy.port)}
    if(props.upload){
      const headers=await credentials()
      if(generation!==run)return
      const paths=fields.source.replace(/"\s*"/g,'";"').split(/[;\r\n]+/).map(v=>v.trim().replace(/^"(.*)"$/,'$1')).filter(Boolean)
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
    if ((await capabilities())?.websocketAuth) await post('/service/websocket/ticket', {})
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
function start(){
  if(busy.value)return
  error.value='';notice.value=''
  if(proxy.useProxy&&(!proxy.proxy.hostname.trim()||!Number.isInteger(proxy.proxy.port)||proxy.proxy.port<1||proxy.proxy.port>65535)){
    error.value='请在传输设置中填写代理地址和有效端口';return
  }
  busy.value=true;started.value=false;session.value=undefined;stats.value={};phase.value='正在建立连接'
  connect(++generation)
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
onMounted(async()=>{if(props.upload){const info=await capabilities();if(info?.batchUploadArchive)local.value=info.download}})
onBeforeUnmount(()=>{generation++;disconnect()})
</script>
<template>
<div class="heading"><h1>{{ upload?'批量上传':'下载并解压' }}</h1></div>
<div class="transfer-layout"><form class="card transfer-form" @submit.prevent="start"><fieldset :disabled="busy">
<template v-if="upload"><h2>目标服务器</h2>
<label class="float"><input v-model="fields.host" placeholder="请输入主机地址和端口" required><span>主机地址</span></label>
<div class="pair"><label class="float"><input v-model="fields.username" autocomplete="username" placeholder="请输入用户名" required><span>用户名</span></label>
<label class="float"><input v-model="fields.password" type="password" autocomplete="current-password" placeholder="请输入密码" required><span>密码</span></label></div></template>
<h2>{{ upload?'文件路径':'下载来源' }}</h2>
<label class="float"><input v-model="fields.source" :placeholder="upload?'输入源路径，多个路径用分号分隔':'输入下载链接或本地压缩包路径'" required><span>{{ upload?'上传路径':'下载链接' }}</span></label>
<label class="float"><input v-model="fields.dest" placeholder="输入服务器上的保存路径" required><span>保存路径</span></label>
<details><summary>传输设置</summary><div class="options">
<template v-if="upload"><button v-if="local.length" type="button" :disabled="probing" @click="probe">{{ probing?'正在检测…':'检测双方支持的压缩格式' }}</button><ArchiveOptions :profiles="profiles" storage-key="uploadProfile" @change="archive=$event"/></template>
<label><input v-model="proxy.useProxy" type="checkbox"> 使用代理</label><div v-if="proxy.useProxy" class="pair"><label>代理主机<input v-model.trim="proxy.proxy.hostname" required></label><label>端口<input type="number" v-model.number="proxy.proxy.port" min="1" max="65535" required></label></div></div></details>
<p v-if="notice" role="status">{{ notice }}</p><button class="primary start" :disabled="probing">{{ upload?'开始上传':'开始下载' }}</button></fieldset></form>
<section class="card statuscard" aria-live="polite"><h2>任务状态</h2><strong class="phase">{{ phase }}</strong><progress v-if="busy||started" :value="stats.percent" max="1"></progress><dl>
<dt>当前文件</dt><dd>{{ stats.currentFile || '—' }}</dd><dt>文件大小</dt><dd>{{ stats.size===undefined?'—':bytes(stats.size) }}</dd><dt>传输速度</dt><dd>{{ stats.speed===undefined?'—':bytes(stats.speed)+'/s' }}</dd>
<dt>已处理文件</dt><dd>{{ stats.id??0 }}<template v-if="stats.fileTotalNum!==undefined"> / {{ stats.fileTotalNum }}</template></dd>
<template v-if="upload && (stats.receivedId??stats.remoteId)!==undefined"><dt>已接收</dt><dd>{{ stats.receivedId??stats.remoteId }}</dd></template></dl>
<button v-if="busy && started" :disabled="stopping" @click="stop">{{ stopping?'正在停止…':'停止传输' }}</button><p v-if="error" role="alert">{{ error }}</p></section></div>
</template>
