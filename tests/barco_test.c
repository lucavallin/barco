#include "log.h"
#include "sec.h"
#include <CUnit/Basic.h>
#include <CUnit/CUError.h>
#include <CUnit/CUnit.h>
#include <CUnit/TestDB.h>
#include <CUnit/TestRun.h>
#include <asm-generic/ioctls.h>
#include <asm/unistd.h>
#include <errno.h>
#include <linux/prctl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

// Returned by run_filtered() when the probe could not be run.
enum { PROBE_NOT_RUN = 255 };

int barco_suite_init(void) { return 0; }
int barco_suite_clean(void) { return 0; }
void barco_test(void) { CU_ASSERT(1 == 1); }

// Runs a probe in a child process restricted by sec_set_seccomp() and returns
// the errno the probe reports. The filter cannot be removed once it is loaded,
// so it must not be applied to the test runner itself.
static int run_filtered(int (*probe)(void)) {
  int status = 0;
  int pid = fork();

  if (pid == 0) {
    // no_new_privs allows loading the filter without CAP_SYS_ADMIN
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || sec_set_seccomp()) {
      _exit(PROBE_NOT_RUN);
    }
    _exit(probe());
  }

  if (pid == -1 || waitpid(pid, &status, 0) == -1 || !WIFEXITED(status)) {
    return PROBE_NOT_RUN;
  }

  return WEXITSTATUS(status);
}

// The probes pass arguments that the kernel rejects (e.g. a bad file
// descriptor) or that have no effect. The errno then tells who answered: the
// filter (the expected error) or the kernel (EBADF, EINVAL or success).
static int errno_of(long result) { return result == -1 ? errno : 0; }

static int probe_tiocsti(void) { return errno_of(ioctl(-1, TIOCSTI, "")); }
static int probe_tiocsti_high_bits(void) {
  return errno_of(syscall(__NR_ioctl, -1, (UINT32_MAX + 1UL) | TIOCSTI, ""));
}
static int probe_tiocgwinsz(void) {
  return errno_of(ioctl(-1, TIOCGWINSZ, NULL));
}
static int probe_fionread(void) { return errno_of(ioctl(-1, FIONREAD, NULL)); }

static int probe_clone3(void) {
  return errno_of(syscall(__NR_clone3, NULL, 0));
}
static void *thread_noop(void *arg) { return arg; }
static int probe_pthread_create(void) {
  pthread_t thread = 0; // NOLINT(misc-include-cleaner)
  int result = pthread_create(&thread, NULL, thread_noop, NULL);
  return result ? result : pthread_join(thread, NULL);
}

static void test_ioctl_blocks_tiocsti(void) {
  CU_ASSERT_EQUAL(run_filtered(probe_tiocsti), EPERM);
  // The kernel only reads the lower 32 bits of the request
  CU_ASSERT_EQUAL(run_filtered(probe_tiocsti_high_bits), EPERM);
}

static void test_ioctl_allows_other_requests(void) {
  CU_ASSERT_EQUAL(run_filtered(probe_tiocgwinsz), EBADF);
  CU_ASSERT_EQUAL(run_filtered(probe_fionread), EBADF);
}

static void test_clone3_reports_enosys(void) {
  CU_ASSERT_EQUAL(run_filtered(probe_clone3), ENOSYS);
}

static void test_threads_work_without_clone3(void) {
  CU_ASSERT_EQUAL(run_filtered(probe_pthread_create), 0);
}

#ifdef __NR_fchmodat2
static int probe_fchmodat2_setuid(void) {
  return errno_of(syscall(__NR_fchmodat2, -1, "file", S_ISUID | S_IRWXU, 0));
}
static int probe_fchmodat2_setgid(void) {
  return errno_of(syscall(__NR_fchmodat2, -1, "file", S_ISGID | S_IRWXU, 0));
}
static int probe_fchmodat2_plain(void) {
  return errno_of(syscall(__NR_fchmodat2, -1, "file", S_IRWXU, 0));
}

static void test_fchmodat2_blocks_setuid_setgid(void) {
  CU_ASSERT_EQUAL(run_filtered(probe_fchmodat2_setuid), EPERM);
  CU_ASSERT_EQUAL(run_filtered(probe_fchmodat2_setgid), EPERM);
}

static void test_fchmodat2_allows_other_modes(void) {
  // ENOSYS (before Linux 6.6) or EBADF, depending on the kernel
  CU_ASSERT_NOT_EQUAL(run_filtered(probe_fchmodat2_plain), EPERM);
  CU_ASSERT_NOT_EQUAL(run_filtered(probe_fchmodat2_plain), PROBE_NOT_RUN);
}
#endif

#ifdef __NR_set_mempolicy_home_node
static int probe_set_mempolicy_home_node(void) {
  return errno_of(syscall(__NR_set_mempolicy_home_node, 0, 0, 0, 0));
}

static void test_set_mempolicy_home_node_is_blocked(void) {
  CU_ASSERT_EQUAL(run_filtered(probe_set_mempolicy_home_node), EPERM);
}
#endif

// The main() function for setting up and running the tests.
// Returns a CUE_SUCCESS on successful running, another
// CUnit error code on failure.
int main(void) {
  CU_pSuite pSuite = NULL;
  unsigned int failures = 0;

  log_set_level(LOG_ERROR);

  /* initialize the CUnit test registry */
  if (CUE_SUCCESS != CU_initialize_registry()) {
    return CU_get_error();
  }

  // Add a suite to the registry
  pSuite = CU_add_suite("barco_suite", barco_suite_init, barco_suite_clean);
  if (NULL == pSuite) {
    CU_cleanup_registry();
    return CU_get_error();
  }

  // Add the tests to the suite
  if (NULL == CU_add_test(pSuite, "test of barco", barco_test) ||
      NULL == CU_add_test(pSuite, "ioctl: TIOCSTI is blocked",
                          test_ioctl_blocks_tiocsti) ||
      NULL == CU_add_test(pSuite, "ioctl: other requests are allowed",
                          test_ioctl_allows_other_requests) ||
      NULL == CU_add_test(pSuite, "clone3: reports ENOSYS",
                          test_clone3_reports_enosys) ||
      NULL == CU_add_test(pSuite, "clone3: threads work without it",
                          test_threads_work_without_clone3) ||
#ifdef __NR_fchmodat2
      NULL == CU_add_test(pSuite, "fchmodat2: setuid and setgid are blocked",
                          test_fchmodat2_blocks_setuid_setgid) ||
      NULL == CU_add_test(pSuite, "fchmodat2: other modes are allowed",
                          test_fchmodat2_allows_other_modes) ||
#endif
#ifdef __NR_set_mempolicy_home_node
      NULL == CU_add_test(pSuite, "set_mempolicy_home_node: is blocked",
                          test_set_mempolicy_home_node_is_blocked) ||
#endif
      0) {
    CU_cleanup_registry();
    return CU_get_error();
  }

  // Run all tests using the CUnit Basic interface
  CU_basic_set_mode(CU_BRM_VERBOSE);
  CU_basic_run_tests();
  failures = CU_get_number_of_failures();
  CU_cleanup_registry();

  // Failed assertions are not CUnit errors, so they must be reported separately
  return failures ? 1 : (int)CU_get_error();
}
