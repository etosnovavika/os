#include "schedy.h"

#include <assert.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "coroed/api/task.h"
#include "coroed/core/spinlock.h"
#include "kthread.h"
#include "uthread.h"

enum {
  /**
   * Количество рабочих потоков для исполнения файберов.
   */
  SCHED_WORKERS_COUNT = (size_t)(8),
};

enum task_priority {
  PRIORITY_HIGH,
  PRIORITY_MEDIUM,
  PRIORITY_LOW,
  PRIORITY_COUNT,
};

/**
 * Задача, выполняющаяся на планировщике.
 *
 * Hint: также тут можно хранить список задач, ожидающих
 *       завершения этой, чтобы уведомить их о данном
 *       событии.
 */
struct task {
  /**
   * Контекст исполнения.
   */
  struct uthread* thread;

  /**
   * Установлен при `UTHREAD_RUNNING`. Указывает на
   * рабочий поток, на котором исполняется задача.
   * Необходим для получения контекста локального
   * планировщика при операциях `yield`, `await`, `submit`.
   */
  struct worker* worker;

  enum {
    /** Готова к исполнению. */
    UTHREAD_RUNNABLE,

    /** Прямо сейчас выполняется. */
    UTHREAD_RUNNING,

    /** Завершена и скоро станет зомби. */
    UTHREAD_FINISHED,

  } state;  // Текущее состояние задачи

  unsigned int yield_count;
  enum task_priority priority;
  struct task* ready_next;
  struct task* all_next;
};

/**
 * Рабочий поток, исполняющий файберы.
 */
struct worker {
  /**
   * Идентификатор рабочего потока.
   */
  size_t index;

  /**
   * Поток операционной системы, на котором
   * исполняется рабочий.
   */
  struct kthread kthread;

  /**
   * Контекст планировщика. Нужно переключиться на него,
   * чтобы вернуться в планировщик.
   */
  struct uthread sched_thread;

  /**
   * В данный момент исполняемая на рабочем
   * задача. Может быть `NULL`.
   */
  struct task* running_task;

  struct {
    size_t steps;     // Сколько шагов было выполнено
    size_t finished;  // Сколько задач было завершено
  } statistics;       // Локальная статистика работяги
};

// Protects the ready queue, task list, and unfinished task count.
static struct spinlock tasks_lock;
struct ready_queue {
  struct task* head;
  struct task* tail;
};

static struct ready_queue ready_queues[PRIORITY_COUNT];

// Give each nonempty queue a turn even if high-priority work keeps arriving.
static const enum task_priority dispatch_order[] = {
    PRIORITY_HIGH, PRIORITY_MEDIUM, PRIORITY_HIGH, PRIORITY_LOW,
    PRIORITY_HIGH, PRIORITY_MEDIUM, PRIORITY_HIGH,
};
static size_t dispatch_index;
static struct task* all_tasks;
static size_t unfinished_tasks;

// Called with tasks_lock held.
static void sched_enqueue(struct task* task) {
  struct ready_queue* queue = &ready_queues[task->priority];
  task->ready_next = NULL;
  if (queue->tail == NULL) {
    queue->head = task;
  } else {
    queue->tail->ready_next = task;
  }
  queue->tail = task;
}

static kthread_id_t kthread_ids[SCHED_WORKERS_COUNT];
static struct worker workers[SCHED_WORKERS_COUNT];

/**
 * Установить рабочего в пустое состояние.
 */
void sched_worker_init(struct worker* worker, size_t index) {
  worker->index = index;
  worker->sched_thread.context = NULL;
  worker->running_task = NULL;
  worker->statistics.steps = 0;
  worker->statistics.finished = 0;
}

void sched_init() {
  spinlock_init(&tasks_lock);
  for (size_t i = 0; i < PRIORITY_COUNT; ++i) {
    ready_queues[i] = (struct ready_queue){0};
  }
  dispatch_index = 0;
  all_tasks = NULL;
  unfinished_tasks = 0;
  for (size_t i = 0; i < SCHED_WORKERS_COUNT; ++i) {
    kthread_ids[i] = 0;
    sched_worker_init(&workers[i], i);
  }
}

/**
 * Находясь в контексте задачи `task`, переключиться
 * в контекст планировщика.
 */
void sched_switch_to_scheduler(struct task* task) {
  struct uthread* sched = &task->worker->sched_thread;
  task->worker = NULL;
  uthread_switch(task->thread, sched);
}

/**
 * Находясь в контексте планировщика, переключиться
 * в контекст задачи `task`. Выполнять ее до следующего
 * невынужденного возвращения в планировщик.
 */
void sched_switch_to(struct worker* worker, struct task* task) {
  assert(task->thread != &worker->sched_thread);

  task->state = UTHREAD_RUNNING;

  task->worker = worker;
  worker->running_task = task;

  struct uthread* sched = &worker->sched_thread;
  uthread_switch(sched, task->thread);
}

// Dequeuing transfers exclusive ownership to the calling worker.
static struct task* sched_acquire_next(bool* done) {
  spinlock_lock(&tasks_lock);
  struct task* task = NULL;
  const size_t slot_count = sizeof(dispatch_order) / sizeof(dispatch_order[0]);
  for (size_t i = 0; i < slot_count; ++i) {
    struct ready_queue* queue = &ready_queues[dispatch_order[dispatch_index]];
    dispatch_index = (dispatch_index + 1) % slot_count;
    if (queue->head == NULL) {
      continue;
    }

    task = queue->head;
    queue->head = task->ready_next;
    if (queue->head == NULL) {
      queue->tail = NULL;
    }
    task->ready_next = NULL;
    break;
  }
  *done = unfinished_tasks == 0;
  spinlock_unlock(&tasks_lock);
  return task;
}

static void sched_release(struct task* task) {
  task->worker = NULL;
  if (task->state == UTHREAD_FINISHED) {
    uthread_free(task->thread);
    task->thread = NULL;
    spinlock_lock(&tasks_lock);
    --unfinished_tasks;
    spinlock_unlock(&tasks_lock);
    return;
  }

  assert(task->state == UTHREAD_RUNNING);
  if (task->priority != PRIORITY_LOW) {
    ++task->yield_count;
    if (task->yield_count == 5) {
      task->priority = PRIORITY_MEDIUM;
    } else if (task->yield_count == 10) {
      task->priority = PRIORITY_LOW;
    }
  }
  task->state = UTHREAD_RUNNABLE;
  spinlock_lock(&tasks_lock);
  sched_enqueue(task);
  spinlock_unlock(&tasks_lock);
}

/**
 * Цикл планировщика. Выполняется, пока есть задачи.
 */
int sched_loop(void* argument) {
  struct worker* worker = argument;
  kthread_ids[worker->index] = kthread_id();

  for (;;) {
    bool done;
    struct task* task = sched_acquire_next(&done);
    if (done) {
      break;
    }
    if (task == NULL) {
      sched_yield();
      continue;
    }

    sched_switch_to(worker, task);

    worker->statistics.steps += 1;
    if (task->state == UTHREAD_FINISHED) {
      worker->statistics.finished += 1;
    }

    worker->running_task = NULL;
    sched_release(task);

    // Hint: где-то здесь можно было бы опросить
    //       механизмы для неблокирующего ввода-вывода
    //       и перевести удовлетворенные BLOCKED
    //       потоки в RUNNABLE состояние.
  }

  return 0;
}


/**
 * Отметить задачу завершенной.
 */
void sched_finish(struct task* task) {
  task->state = UTHREAD_FINISHED;
}

void task_yield(struct task* caller) {
  sched_switch_to_scheduler(caller);
}

void task_exit(struct task* caller) {
  sched_finish(caller);
  task_yield(caller);
}

task_t task_submit(struct task* caller, uthread_routine entry, void* argument) {
  (void)caller;  // Может быть полезно.
  task_t child = sched_submit(*entry, argument);
  return child;
}

task_t sched_submit(uthread_routine entry, void* argument) {
  struct task* task = malloc(sizeof(*task));
  assert(task != NULL);

  task->thread = uthread_allocate();
  assert(task->thread != NULL);
  task->worker = NULL;
  task->yield_count = 0;
  task->priority = PRIORITY_HIGH;
  task->state = UTHREAD_RUNNABLE;
  uthread_reset(task->thread);
  uthread_set_entry(task->thread, entry);
  uthread_set_arg_0(task->thread, task);
  uthread_set_arg_1(task->thread, argument);

  spinlock_lock(&tasks_lock);
  task->all_next = all_tasks;
  all_tasks = task;
  ++unfinished_tasks;
  sched_enqueue(task);
  spinlock_unlock(&tasks_lock);
  return (task_t){.task = task};
}

void sched_start() {
  for (size_t i = 0; i < SCHED_WORKERS_COUNT; ++i) {
    struct worker* worker = &workers[i];
    enum kthread_status status = kthread_create(&worker->kthread, sched_loop, worker);
    assert(status == KTHREAD_SUCCESS);
  }
}

void sched_wait() {
  for (size_t i = 0; i < SCHED_WORKERS_COUNT; ++i) {
    struct worker* worker = &workers[i];
    enum kthread_status status = kthread_join(&worker->kthread);
    assert(status == KTHREAD_SUCCESS);
  }
}

void sched_print_statistics() {
  printf("\nsched statistics\n");

  size_t tasks_count = 0;
  size_t steps_count = 0;
  for (size_t i = 0; i < SCHED_WORKERS_COUNT; ++i) {
    struct worker* worker = &workers[i];
    tasks_count += worker->statistics.finished;
    steps_count += worker->statistics.steps;
  }

  printf("|- tasks executed %zu\n", tasks_count);
  printf("|- steps done     %zu\n", steps_count);

  for (size_t i = 0; i < SCHED_WORKERS_COUNT; ++i) {
    struct worker* worker = &workers[i];
    printf("|- worker %zu %zu\n", i, kthread_ids[i]);
    printf("   |- steps     %zu\n", worker->statistics.steps);
    printf("   |- finished  %zu\n", worker->statistics.finished);
  }
}

void sched_destroy() {
  while (all_tasks != NULL) {
    struct task* task = all_tasks;
    all_tasks = task->all_next;
    if (task->thread != NULL) {
      uthread_free(task->thread);
    }
    free(task);
  }
}
