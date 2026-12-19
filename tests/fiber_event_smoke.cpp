// fiber_event_smoke.cpp — 事件/Mailbox/WaitNode/Timer 基础冒烟
#include "../src/core/fiber_event.h"

#include <cstdio>
#include <thread>
#include <vector>

using namespace pyl;

int main() {
    // ExternalEventQueue 跨线程投递与容量背压
    ExternalEventQueue q(2);
    bool push_ok[4] = {};
    std::thread t([&]() {
        push_ok[0] = q.push(FiberEvent{FiberEventType::TASK_COMPLETED, {1, 1}, 1, 11, {7, 0, nullptr, nullptr}});
        push_ok[1] = q.push(FiberEvent{FiberEventType::USER_MESSAGE, {1, 1}, 2, 12, {8, 0, nullptr, nullptr}});
        push_ok[2] = q.push(FiberEvent{FiberEventType::TIMEOUT, {1, 1}, 3, 13, {9, 0, nullptr, nullptr}});
        push_ok[3] = q.push(FiberEvent{FiberEventType::CANCEL, {1, 1}, 4, 14, {10, 0, nullptr, nullptr}});
    });
    t.join();
    if (!push_ok[0] || !push_ok[1] || push_ok[2] || push_ok[3] || q.size() != 2 || q.dropped() != 2)
        return std::printf("FAIL external queue\n"), 1;
    FiberEvent ev;
    if (!q.pop(ev) || ev.sequence != 1 || ev.payload.a != 7)
        return std::printf("FAIL queue pop fifo\n"), 1;
    if (!q.pop(ev) || ev.sequence != 2)
        return std::printf("FAIL queue pop second\n"), 1;
    if (q.pop(ev))
        return std::printf("FAIL queue empty\n"), 1;

    // Mailbox FIFO / 容量 / 清理
    FiberMailbox mb;
    mb.capacity = 1;
    if (!mb.push(FiberEvent{FiberEventType::USER_MESSAGE, {1, 1}, 1, 0, {1, 0, nullptr, nullptr}}))
        return std::printf("FAIL mailbox push 1\n"), 1;
    if (mb.push(FiberEvent{FiberEventType::USER_MESSAGE, {1, 1}, 2, 0, {2, 0, nullptr, nullptr}}))
        return std::printf("FAIL mailbox cap\n"), 1;
    if (mb.dropped != 1 || !mb.pop(ev) || ev.payload.a != 1 || mb.size() != 0)
        return std::printf("FAIL mailbox fifo\n"), 1;

    // WaitNode 单次完成 + token 校验 + cancel
    FiberWaitState ws;
    WaitNode n1{};
    n1.fiber = {10, 1};
    n1.token = 77;
    ws.sources.push_back(&n1);
    if (ws.complete(n1, 76, 1, 0))
        return std::printf("FAIL wait token mismatch\n"), 1;
    if (!ws.complete(n1, 77, 42, 0) || n1.status != WaitStatus::COMPLETED || n1.result_a != 42)
        return std::printf("FAIL wait complete\n"), 1;
    if (ws.complete(n1, 77, 43, 0))
        return std::printf("FAIL wait complete once\n"), 1;
    WaitNode n2{};
    n2.token = 88;
    ws.cancel_node(n2);
    if (n2.status != WaitStatus::CANCELLED || ws.complete(n2, 88, 1, 0))
        return std::printf("FAIL wait cancel\n"), 1;

    // TimerService：选最近到期、周期重入、取消
    TimerService ts;
    uint64_t t1 = ts.add(100, 0, 1000); // due 1100
    uint64_t t2 = ts.add(50, 0, 1000);  // due 1050
    uint64_t t3 = ts.add(30, 40, 1000); // due 1030, period 40
    if (!ts.cancel(t2))
        return std::printf("FAIL timer cancel\n"), 1;
    std::vector<TimerService::TimerEntry> due;
    ts.poll(1060, due);
    if (due.size() != 1 || due[0].id != t3)
        return std::printf("FAIL timer periodic first\n"), 1;
    due.clear();
    ts.poll(1110, due);
    if (due.size() != 2 || !((due[0].id == t1 && due[1].id == t3) ||
                              (due[0].id == t3 && due[1].id == t1)))
        return std::printf("FAIL timer due order\n"), 1;
    (void)ts.cancel(t3);
    due.clear();
    ts.poll(5000, due);
    if (!due.empty())
        return std::printf("FAIL timer cancelled not fired\n"), 1;

    std::printf("fiber_event_smoke PASS\n");
    return 0;
}
