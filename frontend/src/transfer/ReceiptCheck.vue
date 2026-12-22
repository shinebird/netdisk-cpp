<script setup lang="ts">
import {onBeforeUnmount,ref} from 'vue'
import {verify} from './taskApi'
import type {Task} from './taskTypes'

const props=defineProps<{task:Task}>()
const emit=defineEmits<{update:[task:Task]}>()
const host=ref(''),username=ref(''),password=ref(''),message=ref(''),busy=ref(false)
const controller=new AbortController()
onBeforeUnmount(()=>controller.abort())
async function copy(){
  try{
    await navigator.clipboard.writeText(props.task.receiptId!)
    message.value='已复制回执编号。'
  }catch{message.value='请直接选择上方的回执编号复制。'}
}
async function submit(){
  if(busy.value||props.task.canVerify===false||props.task.state!=='UNCERTAIN')return
  busy.value=true
  message.value=''
  const {signal}=controller
  try{
    const address=host.value.trim()
    if(!address||/[/?#@\\\s]/.test(address)){
      message.value='请输入目标网盘的主机名和 HTTPS 端口。'
      return
    }
    const peer=new URL('https://'+address)
    const account=username.value
    const response=await fetch(peer.origin+'/login',{
      method:'POST',cache:'no-store',redirect:'error',credentials:'omit',
      headers:{'Content-Type':'application/json'},signal:AbortSignal.any([signal,AbortSignal.timeout(15000)]),
      body:JSON.stringify({username:account,password:password.value})
    })
    password.value=''
    const data=response.ok?await response.json():undefined
    if(data?.loginStatus!=='success'||!data.Token){
      message.value='目标网盘登录失败，请检查地址和账号。'
      return
    }
    const result=await verify(props.task,peer.host,account,data.Token,signal)
    if(signal.aborted)return
    emit('update',result)
    message.value=result.errorCode==='PUBLICATION_UNCERTAIN'?'核实结果仍不确定，请检查目标目录。':
      result.state==='UNCERTAIN'?'接收端尚无可确认的回执，请稍后核实或检查目标文件。':'已核实，任务状态已更新。'
  }catch{
    message.value='核实未完成。请检查原目标网盘地址、账号和连接，或刷新任务列表。'
  }finally{password.value='';busy.value=false}
}
</script>

<template>
<div class="check">
  <button type="button" @click="copy" :disabled="busy">复制回执编号</button>
  <form v-if="task.state==='UNCERTAIN'&&task.canVerify!==false" @submit.prevent="submit" autocomplete="off">
    <p>请使用原目标网盘的 HTTPS 地址和上传账号登录。仅查询回执，不会重新上传。</p>
    <label>目标网盘<input v-model="host" placeholder="主机名:HTTPS 端口" required :disabled="busy"></label>
    <label>目标用户名<input v-model="username" required :disabled="busy"></label>
    <label>目标密码<input type="password" v-model="password" required :disabled="busy"></label>
    <button type="submit" :disabled="busy">{{ busy?'核实中…':task.errorCode==='PUBLICATION_UNCERTAIN'?'再次核实':'核实回执' }}</button>
  </form>
  <p role="status" v-if="message">{{ message }}</p>
</div>
</template>

<style scoped>
.check{margin-top:12px;font-size:14px}
form{display:grid;gap:10px;margin-top:12px;background:#f2f8ff;border-radius:8px;padding:12px}
label{display:grid;gap:4px;min-width:0}
input{width:100%;min-width:0}
button{justify-self:start}
p{color:#365675;margin:6px 0}
</style>
