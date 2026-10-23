/**
 * Tony Givargis
 * Copyright (C), 2023-2026
 * University of California, Irvine
 *
 * CS 238P - Operating Systems
 * scheduler.c
 */

 #undef _FORTIFY_SOURCE
 #define _XOPEN_SOURCE 700

 #include <unistd.h>
 #include <signal.h>
 #include <setjmp.h>
 #include <sys/time.h>
 #include "system.h"
 #include "scheduler.h"
 
 /**
  * Needs:
  *   sigsetjmp()
  *   siglongjmp()
  */
 
 /* Cooperative scheduler implementation. */
 
 #define STACK_SIZE (1024 * 1024)
 #define STACK_ALIGNMENT 16

 #define TIME_SLICE_SEC 1
 #define TIME_SLICE_USEC 0
 
 enum thread_state {
     THREAD_NEW,
     THREAD_READY,
     THREAD_RUNNING,
     THREAD_FINISHED
 };
 
 struct thread {
     scheduler_fnc_t function; /*address of _thread_*/
     void *argument; /*points to "hello"*/ 
     void *stack_memory; /*address returned by malloc()*/ 
     void *stack_top; /*address where stack starts being used*/ 
     sigjmp_buf context; /*saved execution state after it pauses*/ 
     enum thread_state state; /*whether it started paused or finished*/ 
     struct thread *next; /*next thread in the waiting queue*/
 };
 
 static struct thread *queue_head = NULL;
 static struct thread *queue_tail = NULL;
 static struct thread *current_thread = NULL;
 static sigjmp_buf scheduler_context;
 static int scheduler_running = 0;
 
 /*
  * This helper starts a function on a fresh stack. It never returns.
  * setjmp/longjmp handle later switches, but cannot create the first stack.
  * Keep the assembly in a separate function so the compiler never has to
  * handle a changed stack pointer inside an ordinary C function.
  */
  extern void scheduler_start_stack(void *stack_top, void (*entry)(void));
 
  /* Apple Silicon Macs: start the entry function on the new stack. */
  __asm__(
      ".text\n"
      ".p2align 2\n"
      ".globl _scheduler_start_stack\n"
      "_scheduler_start_stack:\n"
      "mov sp, x0\n"
      "mov x29, #0\n"
      "blr x1\n"
      "brk #0\n"
  );
 
 /* Put a thread at the back of the ready queue. */
 static void
 queue_add(struct thread *thread)
 {
     thread->next = NULL;
 
     if (queue_tail == NULL) {
         queue_head = thread;
     } else {
         queue_tail->next = thread;
     }
 
     queue_tail = thread;
 }
 
 /* Take the first thread out of the ready queue. */
 static struct thread *
 queue_take(void)
 {
     struct thread *thread;
 
     thread = queue_head;
     queue_head = thread->next;
 
     if (queue_head == NULL) {
         queue_tail = NULL;
     }
 
     thread->next = NULL;
     return thread;
 }
 
 /* Run the user's function, then tell the scheduler that it finished. */
 static void
 thread_entry(void)
 {
     sigset_t set;

     /* The scheduler runs with SIGALRM blocked; threads run unblocked. */
     sigemptyset(&set);
     sigaddset(&set, SIGALRM);
     sigprocmask(SIG_UNBLOCK, &set, NULL);

     current_thread->function(current_thread->argument);
     current_thread->state = THREAD_FINISHED;
     siglongjmp(scheduler_context, 1);
 }
 
 static void
 timer_handler(int signo)
 {
     UNUSED(signo);

     if (current_thread == NULL || current_thread->state != THREAD_RUNNING) {
         return;
     }

     if (sigsetjmp(current_thread->context, 1) == 0) {
         current_thread->state = THREAD_READY;
         siglongjmp(scheduler_context, 1);
     }
 }

 static void
 timer_start(sigset_t *old_mask)
 {
     struct sigaction sa;
     struct itimerval timer;
     sigset_t set;

     memset(&sa, 0, sizeof (sa));
     sa.sa_handler = timer_handler;
     sigemptyset(&sa.sa_mask);
     sigaction(SIGALRM, &sa, NULL);

     /* Keep SIGALRM blocked while the scheduler itself is running. */
     sigemptyset(&set);
     sigaddset(&set, SIGALRM);
     sigprocmask(SIG_BLOCK, &set, old_mask);

     timer.it_interval.tv_sec = TIME_SLICE_SEC;
     timer.it_interval.tv_usec = TIME_SLICE_USEC;
     timer.it_value = timer.it_interval;
     setitimer(ITIMER_REAL, &timer, NULL);
 }

 static void
 timer_stop(const sigset_t *old_mask)
 {
     struct itimerval timer;
     struct sigaction sa;

     memset(&timer, 0, sizeof (timer));
     setitimer(ITIMER_REAL, &timer, NULL);

     memset(&sa, 0, sizeof (sa));
     sa.sa_handler = SIG_DFL;
     sigemptyset(&sa.sa_mask);
     sigaction(SIGALRM, &sa, NULL);

     sigprocmask(SIG_SETMASK, old_mask, NULL);
 }

 int
 scheduler_create(scheduler_fnc_t function, void *argument)
 {
     struct thread *thread;
     void *aligned_stack;
 
     if (function == NULL) {
         TRACE("thread function is NULL");
         return -1;
     }
 
     thread = malloc(sizeof(struct thread));
     if (thread == NULL) {
         TRACE("could not allocate thread record");
         return -1;
     }
 
     /* Extra bytes let us round the starting address up to a multiple of 16. */
     thread->stack_memory = malloc(STACK_SIZE + STACK_ALIGNMENT);
     if (thread->stack_memory == NULL) {
         TRACE("could not allocate thread stack");
         free(thread);
         return -1;
     }
 
     aligned_stack = memory_align(thread->stack_memory, STACK_ALIGNMENT);
     thread->stack_top = (char *)aligned_stack + STACK_SIZE;
     thread->function = function;
     thread->argument = argument;
     thread->state = THREAD_NEW;
     thread->next = NULL;
 
     queue_add(thread);
     return 0;
 }
 
 void
 scheduler_execute(void)
 {
     sigset_t old_mask;

     /* The public API does not allow a nested call to execute(). */
     if (scheduler_running != 0) {
         TRACE("scheduler is already running");
         return;
     }
 
     scheduler_running = 1;
     timer_start(&old_mask);
 
     while (queue_head != NULL) {
         current_thread = queue_take();
 
         /* 0 means save now; 1 means a thread jumped back here. */
         if (sigsetjmp(scheduler_context, 1) == 0) {
             if (current_thread->state == THREAD_NEW) {
                 current_thread->state = THREAD_RUNNING;
                 scheduler_start_stack(current_thread->stack_top, thread_entry);
             } else {
                 current_thread->state = THREAD_RUNNING;
                 siglongjmp(current_thread->context, 1);
             }
         }
 
         /* We are back on the scheduler's stack, so cleanup is safe now. */
         if (current_thread->state == THREAD_FINISHED) {
             free(current_thread->stack_memory);
             free(current_thread);
         } else {
             queue_add(current_thread);
         }
 
         current_thread = NULL;
     }
 
     timer_stop(&old_mask);
     scheduler_running = 0;
 }
 
 void
 scheduler_yield(void)
 {
     if (current_thread == NULL) {
         TRACE("yield must be called from a running thread");
         return;
     }
 
     if (sigsetjmp(current_thread->context, 1) == 0) {
         current_thread->state = THREAD_READY;
         siglongjmp(scheduler_context, 1);
     }
 
     /* When this thread is selected again, setjmp returns 1 and we return. */
 }
