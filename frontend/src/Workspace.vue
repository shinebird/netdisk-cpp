<script setup lang="ts">
import {onMounted,ref} from 'vue'
import {capabilities} from './toolApi'
import AccountMenu from './AccountMenu.vue'
import {login, loginDestination, storedLogin} from './session'
const props=defineProps<{loginPage: boolean}>()
const signedIn=!!(storedLogin().Token&&storedLogin().username)
const username = ref(localStorage.getItem('username') ?? '')
const password = ref('')
const busy = ref(false)
const error = ref('')
const sections = ref([
  {label: '文件管理', description: '浏览目录、预览文件，上传或下载到当前设备。', path: 'files', icon: 'netdisk'},
  {label: '下载并解压', description: '将链接中的文件下载到服务器，并解压到指定目录。', path: 'downloadAndExtract', icon: 'download_and_extract'},
  {label: '批量上传', description: '将本机服务器中的文件发送至另一台服务器。', path: 'batchUploadFiles', icon: 'batch_upload_files'}
])
onMounted(async()=>{
  if(signedIn&&!props.loginPage&&(await capabilities())?.transferTasks===true)
    sections.value.push({label:'后台任务',description:'查看服务器上的传输进度和近期结果。',path:'transferTasks',icon:'netdisk'})
})
async function submit() {
  if (busy.value) return
  busy.value = true
  error.value = ''
  try {
    await login(username.value, password.value)
    location.assign(loginDestination(location.search))
  } catch (cause) {
    error.value = cause instanceof TypeError ? '无法连接服务器，请检查网络后重试。'
      : cause instanceof Error ? cause.message : '登录失败，请重试。'
  } finally {
    busy.value = false
  }
}
</script>

<template>
  <header><nav><a class="brand" href="/user/index"><img src="/user/img/netdisk.svg" alt="">Netdisk</a>
    <AccountMenu v-if="!loginPage&&signedIn"/>
    <a v-else-if="!loginPage" href="/user/login">登录</a></nav></header>
  <main v-if="loginPage" class="login">
    <form @submit.prevent="submit">
      <h1>登录网盘</h1>
      <div class="credential">
        <img src="/user/img/name.svg" alt="">
        <div class="field">
          <input id="username" v-model="username" name="username" placeholder="请输入您的用户名" required autocomplete="username" autocapitalize="none" spellcheck="false">
          <label for="username">用户名</label>
        </div>
      </div>
      <div class="credential">
        <img src="/user/img/password.svg" alt="">
        <div class="field">
          <input id="password" v-model="password" name="password" placeholder="请输入您的密码" required type="password" autocomplete="current-password">
          <label for="password">密码</label>
        </div>
      </div>
      <p v-if="error" role="alert">{{ error }}</p>
      <button :disabled="busy">{{ busy ? '正在登录…' : '登录' }}</button>
    </form>
  </main>
  <main v-else>
    <h1>我的网盘</h1>
    <div class="tools">
      <a v-for="item in sections" :key="item.path" :href="'/user/' + item.path">
        <img :src="'/user/img/' + item.icon + '.svg'" alt="">
        <h2>{{ item.label }}</h2><p>{{ item.description }}</p>
      </a>
    </div>
  </main>
</template>
