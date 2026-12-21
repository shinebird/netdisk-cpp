import type {App} from 'vue'

export function storedLogin(){
  return {username:localStorage.getItem('username')||'',Token:localStorage.getItem('Token')||''}
}
type Login=ReturnType<typeof storedLogin>
export function matches(login:Login){
  const current=storedLogin()
  return login.username===current.username&&login.Token===current.Token
}

function changeLogin(change:()=>void){
  if(navigator.locks)return navigator.locks.request('netdisk-session',change)
  change()
}

export async function clearLogin(login:Login){
  await changeLogin(()=>{
    if(!matches(login))return
    localStorage.removeItem('Token')
    localStorage.removeItem('username')
  })
  window.dispatchEvent(new Event('netdisk-session-changed'))
}

// Unmount before navigation so that pending upload, preview and SockJS work is released.
export function watchLogin(app:App,next=''){
  const original=storedLogin()
  const controller=new AbortController()
  const synchronize=()=>{
    if(matches(original)||controller.signal.aborted)return
    controller.abort()
    app.unmount()
    const current=storedLogin()
    if(current.Token&&current.username)location.reload()
    else location.replace('/user/login'+(next?'?next='+encodeURIComponent(next):''))
  }
  const options={signal:controller.signal}
  window.addEventListener('storage',event=>{
    if(event.key===null||event.key==='Token'||event.key==='username')synchronize()
  },options)
  window.addEventListener('netdisk-session-changed',synchronize,options)
  window.addEventListener('pageshow',synchronize,options)
}

export async function logout(login:Login,scope:'CURRENT'|'ALL',password:string){
  if(!matches(login))throw new Error('登录已切换，请刷新页面。')
  const response=await fetch('/service/session/logout',{
    method:'POST',headers:{...login,'Content-Type':'application/json'},cache:'no-store',redirect:'error',
    signal:AbortSignal.timeout(15000),body:JSON.stringify(scope==='ALL'?{scope,password}:{scope})
  })
  if(response.status===403)throw new Error('密码验证失败，请重新输入。')
  if(response.status===401)throw new Error('登录已失效，请清除本机登录信息。')
  if(!response.ok)throw new Error('退出失败（HTTP '+response.status+'），请重试。')
  const result=await response.json()
  if(result?.logoutStatus!=='success'||result.scope!==scope||
    !Number.isSafeInteger(result.revokedSessions)||result.revokedSessions<1)
    throw new Error('未能确认退出结果，请重试。')
  await clearLogin(login)
}

export async function login(username: string, password: string) {
  const response = await fetch('/login', {
    method: 'POST',
    headers: {'Content-Type': 'application/json'},
    body: JSON.stringify({username, password})
  })
  if (!response.ok) throw new Error('登录服务暂时不可用，请稍后重试。')
  const result = await response.json()
  if (result.loginStatus !== 'success' || typeof result.Token !== 'string' || !result.Token)
    throw new Error('用户名或密码错误。')
  await changeLogin(()=>{
    localStorage.setItem('username', username)
    localStorage.setItem('Token', result.Token)
  })
}

export function loginDestination(query: string) {
  const target = new URLSearchParams(query).get('next')
  return target && ['/user/files', '/user/downloadAndExtract', '/user/batchUploadFiles','/user/transferTasks'].includes(target)
    ? target : '/user/files'
}
