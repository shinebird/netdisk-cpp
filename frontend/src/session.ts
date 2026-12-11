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
  localStorage.setItem('username', username)
  localStorage.setItem('Token', result.Token)
}

export function loginDestination(query: string) {
  const target = new URLSearchParams(query).get('next')
  return target && ['/user/files', '/user/downloadAndExtract', '/user/batchUploadFiles'].includes(target)
    ? target : '/user/files'
}
