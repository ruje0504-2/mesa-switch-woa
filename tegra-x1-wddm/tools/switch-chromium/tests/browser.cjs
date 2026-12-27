'use strict';
const assert=require('node:assert/strict'),{httpURL,resolveInput}=require('../browser/navigation.cjs');
assert.equal(resolveInput('abc def'),'https://cn.bing.com/search?q=abc%20def');
assert.equal(resolveInput('中文','baidu'),'https://www.baidu.com/s?wd=%E4%B8%AD%E6%96%87');
assert.equal(resolveInput('www.bilibili.com'),'https://www.bilibili.com/');
assert.equal(resolveInput('http://localhost:8000/a'),'http://localhost:8000/a');
for(const s of ['file:///a','data:text/html,a','javascript:alert(1)','https://user:pw@x.com','//bad','chrome://settings','about:blank','http://a\\u@b']) {
  assert.equal(resolveInput(s),'',s);assert.equal(httpURL(s),'',s);
}
console.log('PASS navigation and search');
