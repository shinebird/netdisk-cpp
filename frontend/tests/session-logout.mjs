import assert from 'node:assert/strict'
import {openBrowser} from './edge.mjs'

const [origin,destination,source]=process.argv.slice(2)
const password=process.env.NETDISK_TEST_PASSWORD
if(!password||!origin)throw new Error('Expected origin and temporary password')
const {browser,close}=await openBrowser()
const button=(page,name)=>page.getByRole('button',{name,exact:true})
const logout=origin+'/service/session/logout'
const errors=[]
try{
  for(const mobile of [false,true]){
    const context=await browser.newContext({ignoreHTTPSErrors:true,hasTouch:mobile,
      viewport:mobile?{width:390,height:844}:{width:1440,height:900}})
    context.setDefaultTimeout(10000)
    const page=await context.newPage()
    page.on('pageerror',error=>errors.push(error.name))
    async function login(){
      await page.goto(origin+'/user/login')
      await page.getByLabel('用户名').fill('user')
      await page.getByLabel('密码').fill(password)
      await Promise.all([page.waitForURL('**/user/files'),button(page,'登录').click()])
      await page.locator('.fileline .name button').first().waitFor()
    }
    async function menu(p=page){
      const account=button(p,'user')
      if(mobile)await account.tap()
      else await account.press('Enter')
      await p.getByText('当前账号',{exact:true}).waitFor()
      assert.ok(await p.evaluate(()=>document.documentElement.scrollWidth<=innerWidth))
    }
    await login()
    const tabs=[]
    for(const path of ['index','downloadAndExtract','batchUploadFiles']){
      const tab=await context.newPage()
      await tab.goto(origin+'/user/'+path)
      await menu(tab)
      await button(tab,'退出登录').waitFor()
      await tab.keyboard.press('Escape')
      await tab.locator('#session-panel').waitFor({state:'hidden'})
      tabs.push(tab)
    }
    await page.evaluate(()=>localStorage.setItem('sortMethod','byName'))
    await menu()
    await Promise.all([page.waitForURL('**/user/login?next=*'),button(page,'退出登录').click()])
    for(const tab of tabs){
      await tab.waitForURL(url=>url.pathname==='/user/login')
      await tab.close()
    }
    assert.ok(await page.evaluate(()=>!localStorage.getItem('Token')&&!localStorage.getItem('username')
      &&localStorage.getItem('sortMethod')==='byName'))
    console.log('PASS current logout, four tabs, preferences and menu access',mobile?'touch':'keyboard')

    await login()
    await menu()
    await button(page,'退出全部设备').click()
    const dialog=page.getByRole('dialog')
    await dialog.getByLabel('登录密码').fill('wrong')
    await button(dialog,'退出全部设备').click()
    await dialog.getByText(/密码验证失败/).waitFor()
    assert.equal(await dialog.getByLabel('登录密码').inputValue(),'')
    assert.ok(await page.evaluate(()=>!!localStorage.getItem('Token')))
    await dialog.getByLabel('登录密码').fill(password)
    await Promise.all([page.waitForURL('**/user/login?next=*'),button(dialog,'退出全部设备').click()])
    assert.ok(!await page.evaluate(p=>JSON.stringify(localStorage).includes(p),password))
    console.log('PASS incorrect password, retry and all-device logout')
    if(!mobile){
      await login()
      const openTarget=async()=>{
        await page.getByLabel('目录路径').fill(destination)
        await button(page,'转到').click()
        await page.locator('.crumb').filter({hasText:destination}).waitFor()
        await page.getByText(/单个或多个文件可断点续传/).waitFor()
      }
      await openTarget()
      const write='**/service/file/uploads/write',step=8388608
      let release,hold=true
      const gate=new Promise(resolve=>{release=resolve})
      const offsets=[]
      await page.route(write,async route=>{
        const offset=Number(route.request().headers()['upload-offset'])
        offsets.push(offset)
        if(offset!==step||!hold)return route.continue()
        hold=false
        await gate
        await route.abort().catch(()=>{})
      })
      const second=page.waitForRequest(r=>r.url().endsWith('/uploads/write')&&
        Number(r.headers()['upload-offset'])===step)
      await page.locator('input[type=file]').setInputFiles(source)
      await second
      try{
        await menu()
        await button(page,'退出登录').click()
        await dialog.getByText(/保留已确认进度/).waitFor()
        await button(dialog,'取消').click()
        await menu()
        await button(page,'退出登录').click()
        await Promise.all([page.waitForURL('**/user/login?next=*'),button(dialog,'退出登录').click()])
      }finally{release()}
      await login()
      await openTarget()
      const task=page.getByRole('article',{name:'session-retry.bin',exact:true})
      const picker=page.waitForEvent('filechooser')
      await button(task,'重新选择原文件').click()
      await (await picker).setFiles(source)
      await task.getByText('上传成功',{exact:true}).waitFor()
      assert.deepEqual(offsets,[0,step,step])
      await page.unroute(write)
      console.log('PASS active warning, dismiss, logout and browser resume at confirmed checkpoint')

      await page.route(logout,route=>route.abort())
      await menu()
      await button(page,'退出登录').click()
      await dialog.getByRole('alert').waitFor()
      assert.ok(await page.evaluate(()=>!!localStorage.getItem('Token')))
      await button(dialog,'取消').click()
      await page.unroute(logout)

      // Change the login after the old request was accepted but before its reply.
      await page.route(logout,async route=>{
        const reply=await route.fetch()
        const fresh=await context.request.post(origin+'/login',{data:{username:'user',password}})
        const token=(await fresh.json()).Token
        await page.evaluate(value=>localStorage.setItem('Token',value),token)
        await route.fulfill({response:reply})
      })
      await menu()
      const reloaded=page.waitForEvent('load')
      await button(page,'退出登录').click()
      await reloaded
      await page.locator('.fileline .name button').first().waitFor()
      await page.unroute(logout)
      assert.ok(await page.evaluate(async()=> (await fetch('/service/capabilities',
        {headers:{username:'user',Token:localStorage.getItem('Token')}})).ok))
      console.log('PASS failed logout and stale success after a new login')

      for(const legacy of [404,200]){
        if(legacy===200)await login()
        await page.goto(origin+'/user/index')
        let calls=0
        await page.route(logout,route=>{calls++;return route.abort()})
        await page.route('**/service/capabilities',route=>route.fulfill({status:legacy,json:{
          version:1,download:[{method:'tar',codec:'',minLevel:0,maxLevel:0,defaultLevel:0}]}}))
        await menu()
        await button(page,'清除本机登录信息').click()
        await dialog.getByText(/仍然有效/).waitFor()
        await Promise.all([page.waitForURL('**/user/login'),button(dialog,'清除本机登录信息').click()])
        assert.equal(calls,0)
        await page.unroute(logout)
        await page.unroute('**/service/capabilities')
      }
      console.log('PASS local-only logout on legacy Java and C++ capability responses')
    }
    await context.close()
  }
  assert.deepEqual(errors,[])
}finally{await close()}
