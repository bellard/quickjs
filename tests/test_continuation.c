/*
 * QuickJS continuation data test
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../quickjs.h"
#include "../cutils.h"

static JSClassID token_class_id;
static int live_tokens;

typedef struct {
    int id;
    JSValue ref;
} TokenData;

static void token_finalizer(JSRuntime *rt, JSValue val)
{
    TokenData *td = JS_GetOpaque(val, token_class_id);
    if (td) {
        JS_FreeValueRT(rt, td->ref);
        js_free_rt(rt, td);
        live_tokens--;
    }
}

static void token_mark(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func)
{
    TokenData *td = JS_GetOpaque(val, token_class_id);
    if (td)
        JS_MarkValue(rt, td->ref, mark_func);
}

static const JSClassDef token_class = {
    "ContinuationToken",
    .finalizer = token_finalizer,
    .gc_mark = token_mark,
};

static JSValue new_token(JSContext *ctx, int id)
{
    JSValue obj;
    TokenData *td;

    obj = JS_NewObjectClass(ctx, token_class_id);
    if (JS_IsException(obj))
        return obj;
    td = js_mallocz(ctx, sizeof(*td));
    if (!td) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    td->id = id;
    td->ref = JS_UNDEFINED;
    JS_SetOpaque(obj, td);
    live_tokens++;
    return obj;
}

static JSValue js_get_cont_id(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    JSValue val = JS_GetContinuationData(JS_GetRuntime(ctx));
    TokenData *td;
    int id = -1;

    if (JS_IsUndefined(val))
        return JS_NewInt32(ctx, -1);
    td = JS_GetOpaque(val, token_class_id);
    if (td)
        id = td->id;
    JS_FreeValue(ctx, val);
    return JS_NewInt32(ctx, id);
}

static void drain_jobs(JSRuntime *rt)
{
    JSContext *ctx1;
    int err;

    for(;;) {
        err = JS_ExecutePendingJob(rt, &ctx1);
        if (err <= 0) {
            if (err < 0) {
                JSValue exc = JS_GetException(ctx1);
                const char *str = JS_ToCString(ctx1, exc);
                fprintf(stderr, "unhandled job exception: %s\n",
                        str ? str : "<error>");
                JS_FreeCString(ctx1, str);
                JS_FreeValue(ctx1, exc);
                abort();
            }
            break;
        }
    }
}

static JSValue eval_checked(JSContext *ctx, const char *buf)
{
    JSValue val = JS_Eval(ctx, buf, strlen(buf), "<test>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(val)) {
        JSValue exc = JS_GetException(ctx);
        const char *str = JS_ToCString(ctx, exc);
        fprintf(stderr, "eval exception: %s\n", str ? str : "<error>");
        JS_FreeCString(ctx, str);
        JS_FreeValue(ctx, exc);
        abort();
    }
    return val;
}

static void run_in_continuation(JSContext *ctx, int id, JSValueConst fn)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSValue prev, tok, arg, ret;

    tok = new_token(ctx, id);
    assert(!JS_IsException(tok));
    prev = JS_GetContinuationData(rt);
    JS_SetContinuationData(rt, tok);
    JS_FreeValue(ctx, tok);
    arg = JS_NewInt32(ctx, id);
    ret = JS_Call(ctx, fn, JS_UNDEFINED, 1, (JSValueConst *)&arg);
    JS_FreeValue(ctx, arg);
    assert(!JS_IsException(ret));
    JS_FreeValue(ctx, ret);
    JS_SetContinuationData(rt, prev);
    JS_FreeValue(ctx, prev);
}

static void test_shared_promises_and_finrec(void)
{
    JSRuntime *rt;
    JSContext *ctx;
    JSValue global, fn, trigger, check, v;
    const char *str;

    static const char script[] =
        "globalThis.log = [];\n"
        "let sharedResolve;\n"
        "let sharedPromise;\n"
        "const fr = new FinalizationRegistry((tag) => {\n"
        "    log.push('finrec:' + tag + ':' + getContId());\n"
        "});\n"
        "function registerFinrec() {\n"
        "    fr.register({}, 'dead');\n"
        "}\n"
        "async function deepHelper() {\n"
        "    if (!sharedPromise)\n"
        "        sharedPromise = new Promise(r => { sharedResolve = r; });\n"
        "    await sharedPromise;\n"
        "    return getContId();\n"
        "}\n"
        "async function* genChunks() {\n"
        "    await Promise.resolve();\n"
        "    yield getContId();\n"
        "}\n"
        "async function handle(expected) {\n"
        "    const a = await deepHelper();\n"
        "    const [b, c] = await Promise.all([\n"
        "        Promise.resolve().then(() => getContId()),\n"
        "        { then(r) { r(getContId()); } },\n"
        "    ]);\n"
        "    let d = -1;\n"
        "    for await (const x of genChunks())\n"
        "        d = x;\n"
        "    await Promise.resolve().finally(() => {\n"
        "        log.push('fin:' + expected + ':' + getContId());\n"
        "    });\n"
        "    log.push('res:' + expected + ':' + a + ',' + b + ',' + c + ',' + d);\n"
        "}\n"
        "function resolveShared() { sharedResolve('ok'); }\n"
        "function getLog() { return log.join('|'); }\n";

    rt = JS_NewRuntime();
    assert(rt != NULL);
    JS_NewClass(rt, token_class_id, &token_class);
    ctx = JS_NewContext(rt);
    assert(ctx != NULL);

    v = JS_GetContinuationData(rt);
    assert(JS_IsUndefined(v));

    global = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, global, "getContId",
                      JS_NewCFunction(ctx, js_get_cont_id, "getContId", 0));
    v = eval_checked(ctx, script);
    JS_FreeValue(ctx, v);

    fn = JS_GetPropertyStr(ctx, global, "handle");
    run_in_continuation(ctx, 100, fn);
    run_in_continuation(ctx, 200, fn);
    JS_FreeValue(ctx, fn);

    /* Trigger FinalizationRegistry while continuation 300 is active */
    fn = JS_GetPropertyStr(ctx, global, "registerFinrec");
    {
        JSValue tok = new_token(ctx, 300);
        JS_SetContinuationData(rt, tok);
        JS_FreeValue(ctx, tok);
        v = JS_Call(ctx, fn, JS_UNDEFINED, 0, NULL);
        JS_FreeValue(ctx, v);
        JS_RunGC(rt);
        JS_SetContinuationData(rt, JS_UNDEFINED);
    }
    JS_FreeValue(ctx, fn);

    /* Settle the shared promise with no active continuation set */
    trigger = JS_GetPropertyStr(ctx, global, "resolveShared");
    v = JS_Call(ctx, trigger, JS_UNDEFINED, 0, NULL);
    assert(!JS_IsException(v));
    JS_FreeValue(ctx, v);
    JS_FreeValue(ctx, trigger);

    drain_jobs(rt);

    v = JS_GetContinuationData(rt);
    assert(JS_IsUndefined(v));

    check = JS_GetPropertyStr(ctx, global, "getLog");
    v = JS_Call(ctx, check, JS_UNDEFINED, 0, NULL);
    str = JS_ToCString(ctx, v);
    assert(str != NULL);
    assert(strcmp(str,
                  "finrec:dead:-1|"
                  "fin:100:100|fin:200:200|"
                  "res:100:100,100,100,100|res:200:200,200,200,200") == 0);
    JS_FreeCString(ctx, str);
    JS_FreeValue(ctx, v);
    JS_FreeValue(ctx, check);
    JS_FreeValue(ctx, global);

    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    assert(live_tokens == 0);
}

static JSValue dummy_job(JSContext *ctx, int argc, JSValueConst *argv)
{
    return JS_UNDEFINED;
}

static void test_gc_cycles_and_pending_jobs(void)
{
    JSRuntime *rt;
    JSContext *ctx;
    JSValue then_fn, tok;
    JSAtom then_atom;
    int i, rc;

    rt = JS_NewRuntime();
    assert(rt != NULL);
    JS_NewClass(rt, token_class_id, &token_class);
    ctx = JS_NewContext(rt);
    assert(ctx != NULL);
    then_atom = JS_NewAtom(ctx, "then");
    then_fn = eval_checked(ctx, "(x => x)");

    /* Cycle: Promise -> reaction.continuation_data (TokenData.ref) -> Promise */
    for(i = 0; i < 16; i++) {
        JSValue promise, resolving_funcs[2], ret;
        TokenData *td;

        promise = JS_NewPromiseCapability(ctx, resolving_funcs);
        assert(!JS_IsException(promise));
        /* Drop resolving functions so promise never settles */
        JS_FreeValue(ctx, resolving_funcs[0]);
        JS_FreeValue(ctx, resolving_funcs[1]);

        tok = new_token(ctx, i);
        td = JS_GetOpaque(tok, token_class_id);
        td->ref = JS_DupValue(ctx, promise);

        JS_SetContinuationData(rt, tok);
        JS_FreeValue(ctx, tok);
        ret = JS_Invoke(ctx, promise, then_atom, 1,
                        (JSValueConst *)&then_fn);
        assert(!JS_IsException(ret));
        JS_FreeValue(ctx, ret);
        JS_FreeValue(ctx, promise);
        JS_SetContinuationData(rt, JS_UNDEFINED);
    }
    JS_FreeValue(ctx, then_fn);
    JS_FreeAtom(ctx, then_atom);

    assert(live_tokens == 16);
    JS_RunGC(rt);
    assert(live_tokens == 0);

    /* Leave an unexecuted job in rt->job_list when JS_FreeRuntime() runs */
    tok = new_token(ctx, 999);
    JS_SetContinuationData(rt, tok);
    JS_FreeValue(ctx, tok);
    rc = JS_EnqueueJob(ctx, dummy_job, 0, NULL);
    assert(rc == 0);
    JS_SetContinuationData(rt, JS_UNDEFINED);
    assert(live_tokens == 1);

    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    assert(live_tokens == 0);
}

static JSContext *reentrant_ctx;
static int reentrant_jobs;
static int free_rt_undefined;

static JSValue reentrant_job(JSContext *ctx, int argc, JSValueConst *argv)
{
    JSValue data = JS_GetContinuationData(JS_GetRuntime(ctx));
    assert(JS_IsUndefined(data));
    reentrant_jobs++;
    return JS_UNDEFINED;
}

static void queueing_finalizer(JSRuntime *rt, JSValue val)
{
    JS_EnqueueJob(reentrant_ctx, reentrant_job, 0, NULL);
}

static void free_rt_finalizer(JSRuntime *rt, JSValue val)
{
    JSValue data = JS_GetContinuationData(rt);
    free_rt_undefined = JS_IsUndefined(data);
    JS_FreeValueRT(rt, data);
}

static void test_finalizer_reentrancy(void)
{
    JSRuntime *rt;
    JSContext *ctx;
    JSClassID q_id = 0, f_id = 0;
    JSValue obj;
    int rc;

    static const JSClassDef q_def = { "QueueOnFree", .finalizer = queueing_finalizer };
    static const JSClassDef f_def = { "ReadOnFreeRT", .finalizer = free_rt_finalizer };

    JS_NewClassID(&q_id);
    JS_NewClassID(&f_id);

    /* Finalizer triggered at end of JS_ExecutePendingJob sees restored data */
    rt = JS_NewRuntime();
    assert(rt != NULL);
    JS_NewClass(rt, q_id, &q_def);
    ctx = JS_NewContext(rt);
    assert(ctx != NULL);
    reentrant_ctx = ctx;
    reentrant_jobs = 0;

    obj = JS_NewObjectClass(ctx, q_id);
    JS_SetContinuationData(rt, obj);
    JS_FreeValue(ctx, obj);
    rc = JS_EnqueueJob(ctx, dummy_job, 0, NULL);
    assert(rc == 0);
    JS_SetContinuationData(rt, JS_UNDEFINED);
    drain_jobs(rt);
    assert(reentrant_jobs == 1);

    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);

    /* Finalizer triggered during JS_FreeRuntime sees JS_UNDEFINED */
    rt = JS_NewRuntime();
    assert(rt != NULL);
    JS_NewClass(rt, f_id, &f_def);
    ctx = JS_NewContext(rt);
    assert(ctx != NULL);
    free_rt_undefined = 0;

    obj = JS_NewObjectClass(ctx, f_id);
    JS_SetContinuationData(rt, obj);
    JS_FreeValue(ctx, obj);
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    assert(free_rt_undefined == 1);
}

int main(void)
{
    JS_NewClassID(&token_class_id);
    test_shared_promises_and_finrec();
    test_gc_cycles_and_pending_jobs();
    test_finalizer_reentrancy();
    return 0;
}
