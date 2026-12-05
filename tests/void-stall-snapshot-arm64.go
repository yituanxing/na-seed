// Read-only AArch64 process/thread state snapshot for the genuine Void Xfce
// session. Cross-compile on GitHub's x86 runner with Go, not a custom ABI.
// Briefly ptrace-stops a thread, records architectural register + stack state,
// and always detaches. No user process code or GPU rendering is modified.
package main

import (
 "encoding/binary"
 "fmt"
 "os"
 "strconv"
 "syscall"
)

func snapshot(arg string) {
 tid, err := strconv.Atoi(arg)
 if err != nil || tid < 2 { return }
 if err := syscall.PtraceAttach(tid); err != nil {
  fmt.Printf("VOID_ARM64_PTRACE_ATTACH_ERROR tid=%d error=%v\n", tid, err)
  return
 }
 defer func() {
  if err := syscall.PtraceDetach(tid); err != nil {
   fmt.Printf("VOID_ARM64_PTRACE_DETACH_ERROR tid=%d error=%v\n", tid, err)
  }
 }()
 var status syscall.WaitStatus
 _, err = syscall.Wait4(tid, &status, syscall.WALL, nil)
 if err != nil || !status.Stopped() {
  fmt.Printf("VOID_ARM64_PTRACE_STOP_ERROR tid=%d status=0x%x error=%v\n", tid, uint32(status), err)
  return
 }
 var regs syscall.PtraceRegs
 if err := syscall.PtraceGetRegs(tid, &regs); err != nil {
  fmt.Printf("VOID_ARM64_PTRACE_REGS_ERROR tid=%d error=%v\n", tid, err)
  return
 }
 fmt.Printf("VOID_ARM64_PTRACE_SNAPSHOT tid=%d pc=0x%x sp=0x%x lr=0x%x x0=0x%x x1=0x%x x2=0x%x x3=0x%x x8=0x%x pstate=0x%x\n",
  tid, regs.Pc, regs.Sp, regs.Regs[30], regs.Regs[0], regs.Regs[1],
  regs.Regs[2], regs.Regs[3], regs.Regs[8], regs.Pstate)
 var data [96]byte
 if n,err := syscall.PtracePeekData(tid, uintptr(regs.Sp), data[:]); err == nil && n >= 8 {
  for k := 0; k+8 <= n; k+=8 {
   fmt.Printf("VOID_ARM64_STACK_WORD tid=%d slot=%d addr=0x%x value=0x%x\n",
    tid, k/8, regs.Sp+uint64(k), binary.LittleEndian.Uint64(data[k:k+8]))
  }
 } else {
  fmt.Printf("VOID_ARM64_STACK_READ_ERROR tid=%d read=%d error=%v\n", tid, n, err)
 }
}

func main() { for _,arg := range os.Args[1:] { snapshot(arg) } }
