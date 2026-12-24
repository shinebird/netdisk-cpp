<script setup lang="ts">
import {defineAsyncComponent,nextTick,onBeforeUnmount,onMounted,ref} from 'vue'
import {clearLogin,logout,matches,storedLogin} from './session'
import {parseCapabilities} from './toolApi'

const ServerStatus=defineAsyncComponent(()=>import('./status/ServerStatus.vue'))
const available=ref(false),monitor=ref(false)
function dismissMonitor(){
  monitor.value=false
  void nextTick(()=>trigger.value?.focus())
}
const props=defineProps<{active?:boolean}>()
const login=storedLogin()
const root=ref<HTMLElement>(),trigger=ref<HTMLButtonElement>(),dialog=ref<HTMLDialogElement>()
const opened=ref(false),checking=ref(false),saving=ref(false)
const current=ref(false),all=ref(false),failed=ref(false)
const message=ref(''),password=ref(''),error=ref('')
const action=ref<'CURRENT'|'ALL'|'LOCAL'>('CURRENT')
const labels={CURRENT:'退出登录',ALL:'退出全部设备',LOCAL:'清除本机登录信息'}
let probe:AbortController|undefined

function closeMenu(){
  opened.value=false
  probe?.abort()
}
function outside(event:Event){
  if(!root.value?.contains(event.target as Node))closeMenu()
}
onMounted(()=>document.addEventListener('pointerdown',outside))
onBeforeUnmount(()=>{closeMenu();document.removeEventListener('pointerdown',outside);password.value=''})

async function toggle(){
  if(opened.value){closeMenu();return}
  opened.value=checking.value=true
  available.value=current.value=all.value=failed.value=false
  message.value=''
  const controller=probe=new AbortController()
  try{
    const response=await fetch('/service/capabilities',{headers:login,cache:'no-store',redirect:'error',
      signal:AbortSignal.any([controller.signal,AbortSignal.timeout(10000)])})
    if(response.status===401){message.value='登录已失效。';return}
    if(response.status===404){message.value='此版本只支持清除本机登录信息。';return}
    if(!response.ok)throw new Error()
    const caps=parseCapabilities(await response.json())
    controller.signal.throwIfAborted()
    if(!caps||[caps.sessionLogout,caps.logoutAllSessions].some(v=>v!==undefined&&typeof v!=='boolean'))
      throw new Error()
    available.value=caps.serverStatus===true
    current.value=caps.sessionLogout===true
    all.value=current.value&&caps.logoutAllSessions===true
    if(!current.value)message.value='此版本只支持清除本机登录信息。'
  }catch{
    if(!controller.signal.aborted){
      failed.value=true
      message.value='无法确认服务器的退出功能。'
    }
  }finally{if(controller===probe)checking.value=false}
}
function dismiss(){
  if(saving.value)return
  dialog.value?.close()
  password.value=error.value=''
  trigger.value?.focus()
}
function choose(mode:typeof action.value){
  action.value=mode
  error.value=password.value=''
  closeMenu()
  if(mode==='CURRENT'&&!props.active)void submit()
  else dialog.value?.showModal()
}
async function submit(){
  if(saving.value||!matches(login))return
  saving.value=true
  error.value=''
  try{
    if(action.value==='LOCAL')await clearLogin(login)
    else await logout(login,action.value,password.value)
  }catch(e){
    if(!matches(login))return
    password.value=''
    error.value=e instanceof Error&&e.name==='Error'?e.message:'无法确认服务器已退出，请重试。'
    if(!dialog.value?.open)dialog.value?.showModal()
  }finally{saving.value=false}
}
</script>

<template>
<div ref="root" class="account" @keydown.esc="closeMenu();trigger?.focus()"
  @focusout="e=>{if(e.relatedTarget&&!root?.contains(e.relatedTarget as Node))closeMenu()}">
  <button ref="trigger" type="button" class="toggle" :aria-expanded="opened" aria-controls="session-panel"
    :disabled="saving" @click="toggle"><span>{{ saving?'正在退出…':login.username }}</span><span aria-hidden="true">▾</span></button>
  <section v-if="opened" id="session-panel" class="panel" aria-label="登录管理">
    <p>当前账号</p><strong>{{ login.username }}</strong>
    <p v-if="checking" role="status">正在检查登录状态…</p>
    <template v-else>
      <p v-if="message">{{ message }}</p>
      <button v-if="failed" @click="closeMenu();toggle()">重试</button>
      <button v-if="available" @click="closeMenu();monitor=true">服务器状态</button>
      <button v-if="current" @click="choose('CURRENT')">退出登录</button>
      <button v-if="all" @click="choose('ALL')">退出全部设备</button>
      <button v-if="!current" @click="choose('LOCAL')">清除本机登录信息</button>
    </template>
  </section>
  <dialog ref="dialog" aria-labelledby="session-title" @cancel.prevent="dismiss" @keydown.esc.stop>
    <form @submit.prevent="submit">
      <h2 id="session-title">{{ labels[action] }}</h2>
      <p>当前账号　<strong>{{ login.username }}</strong></p>
      <p v-if="action==='ALL'">所有设备都需要重新登录，已生成的批量下载链接将失效。</p>
      <p v-if="action==='LOCAL'">仅清除此浏览器的登录信息。服务器上的会话和下载链接可能仍然有效。</p>
      <p v-if="active">离开页面可能中断浏览器上传或进度显示。可续传的任务会保留已确认进度。</p>
      <p v-if="action==='CURRENT'">当前登录生成的批量下载链接将失效。</p>
      <label v-if="action==='ALL'">登录密码
        <input v-model="password" type="password" required autofocus autocomplete="current-password" :disabled="saving">
      </label>
      <p v-if="error" role="alert">{{ error }}</p>
      <button v-if="error&&action!=='LOCAL'" type="button" :disabled="saving"
        @click="choose('LOCAL')">仅清除本机登录信息</button>
      <div class="choices">
        <button type="button" :disabled="saving" @click="dismiss">取消</button>
        <button class="accept" :disabled="saving">{{ saving?'正在退出…':labels[action] }}</button>
      </div>
    </form>
  </dialog>
</div>
<ServerStatus v-if="monitor" @close="dismissMonitor"/>
</template>

<style scoped>
.account{position:relative;min-width:0;color:#183653;font-size:1rem;overflow-wrap:anywhere}
.account button{font:inherit;border:0;border-radius:8px;background:white;color:#135fab;min-height:44px;padding:9px 12px;margin:0;transition:background .16s}
.account button:hover,.account button[aria-expanded=true]{background:#eaf4ff}
.toggle{display:flex;align-items:center;gap:10px;max-width:42vw}
.toggle span:first-child{overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.panel,dialog{background:white;color:inherit;border:1px solid #ccdff2;border-radius:14px;box-shadow:0 12px 36px #123d6821;padding:16px}
.panel{position:absolute;z-index:10;right:0;top:calc(100% + 6px);width:min(260px,90vw)}
.panel strong{display:block;margin:2px 0 10px;border-bottom:1px solid #e0eaf4;padding-bottom:10px}
.panel button{width:100%;text-align:left}
.account p{margin:0;font-size:14px;line-height:1.6;color:#48627a}
.account p[role=alert]{color:#992c20}
dialog{width:min(400px,90vw);padding:24px}
dialog::backdrop{background:#17314973}
.account form{display:grid;gap:14px;padding:0;border:0}
.account h2{font-size:20px;margin:0}
.account input[type=password]{display:block;font:inherit;width:100%;min-height:44px;margin-top:6px;padding:8px;border:1px solid #93abc1;border-radius:8px}
.choices{display:flex;justify-content:flex-end;gap:8px;flex-wrap:wrap}
.account .accept{background:#1269bd;color:white}
.account .accept:hover{background:#09579e}
</style>
