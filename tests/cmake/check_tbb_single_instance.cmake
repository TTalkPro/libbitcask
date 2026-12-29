# S90：TBB_VERSION=1 时进程里每份初始化了的 oneTBB 各往 stderr 打一块版本信息
# （首行「oneTBB: VERSION<TAB>x.y.z」）。宿主（探针程序）自己用 TBB + 经 C API 用 libbitcask：
#   共享 TBB ⇒ 恰好 1 块（同一份）；私有静态 TBB ⇒ 恰好 2 块（各一份，互不可见）。
#   cmake -DEXE=<探针> -DEXPECT=<1|2> -P check_tbb_single_instance.cmake
if(NOT EXE OR NOT EXPECT)
  message(FATAL_ERROR "check_tbb_single_instance：需要 -DEXE= 与 -DEXPECT=")
endif()
set(ENV{TBB_VERSION} 1)
execute_process(COMMAND "${EXE}" OUTPUT_VARIABLE out ERROR_VARIABLE err RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "探针退出码 ${rc}\n${out}\n${err}")
endif()
string(REGEX MATCHALL "(^|\n)(one)?TBB: VERSION[ \t]+[^\n]*" blocks "${out}\n${err}")
list(LENGTH blocks n)
if(NOT n EQUAL EXPECT)
  message(FATAL_ERROR "TBB_VERSION=1 下看到 ${n} 块 oneTBB 版本信息（要 ${EXPECT} 块）：${blocks}")
endif()
message(STATUS "check_tbb_single_instance：${n} 块（${blocks}）")
