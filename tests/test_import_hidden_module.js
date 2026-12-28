import { assert } from "./assert.js";

(async() => {
    var ex = false;
    try {
        await import(".hidden.js");
    } catch (e) {
        ex = true;
        assert(e instanceof ReferenceError && e.message === `could not load module filename '.hidden.js'`);
    }
    assert(ex, true, "exception expected");
})();

(async() => {
    var module = await import("./.hidden.js");
    assert(module.default, "This module is hidden.");
})();
