/* Local time on DST transition days. Run with
   TZ=EST5EDT,M3.2.0,M11.1.0 or TZ=CET-1CEST,M3.5.0,M10.5.0/3 */
import { assert } from "./assert.js";

function local(y, m, d, h, mi)
{
    return new Date(y, m, d, h, mi).toISOString();
}

function test_new_york()
{
    /* 2024-03-10 02:00 EST -> 03:00 EDT */
    assert(local(2024, 2, 10, 1, 30), "2024-03-10T06:30:00.000Z");
    assert(local(2024, 2, 10, 2, 30), "2024-03-10T07:30:00.000Z"); /* skipped */
    assert(local(2024, 2, 10, 3, 30), "2024-03-10T07:30:00.000Z");
    assert(local(2024, 2, 10, 6, 30), "2024-03-10T10:30:00.000Z");
    /* 2024-11-03 02:00 EDT -> 01:00 EST */
    assert(local(2024, 10, 3, 1, 30), "2024-11-03T05:30:00.000Z"); /* repeated */
    assert(local(2024, 10, 3, 2, 30), "2024-11-03T07:30:00.000Z");
    assert(local(2024, 10, 3, 3, 30), "2024-11-03T08:30:00.000Z");

    var d = new Date(2024, 2, 9, 3, 30);
    d.setDate(d.getDate() + 1);
    assert(d.toISOString(), "2024-03-10T07:30:00.000Z");
    assert(d.getHours(), 3);
    assert(Date.parse("2024-03-10T03:30:00"), Date.parse("2024-03-10T07:30:00Z"));
}

function test_berlin()
{
    /* 2024-03-31 02:00 CET -> 03:00 CEST */
    assert(local(2024, 2, 31, 1, 30), "2024-03-31T00:30:00.000Z");
    assert(local(2024, 2, 31, 2, 30), "2024-03-31T01:30:00.000Z"); /* skipped */
    assert(local(2024, 2, 31, 3, 30), "2024-03-31T01:30:00.000Z");
    /* 2024-10-27 03:00 CEST -> 02:00 CET */
    assert(local(2024, 9, 27, 1, 30), "2024-10-26T23:30:00.000Z");
    assert(local(2024, 9, 27, 2, 30), "2024-10-27T00:30:00.000Z"); /* repeated */
    assert(local(2024, 9, 27, 3, 30), "2024-10-27T02:30:00.000Z");
}

switch (new Date(2024, 0, 1).getTimezoneOffset()) {
case 300:
    test_new_york();
    break;
case -60:
    test_berlin();
    break;
default:
    throw Error("unexpected time zone");
}
