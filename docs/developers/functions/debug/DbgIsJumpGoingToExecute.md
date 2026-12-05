# DbgIsJumpGoingToExecute

Checks if the branch at an address will be taken, or if the condition of a conditional instruction is met, based on the current thread's flags.

```c++
bool DbgIsJumpGoingToExecute(duint addr);
```

## Parameters

`addr` Address of the instruction to check.

## Return Value

Returns true for `jmp`, `call` and `ret`, and for conditional jumps (`jcc`, `jcxz`, `loop`) that will be taken. For `cmovcc`, `fcmovcc` and `setcc` it returns true if the condition is met. Returns false for other instructions or if the instruction can't be read.

## Example

```c++
duint cip = DbgValFromString("cip");
if(DbgIsJumpGoingToExecute(cip))
    GuiAddLogMessage("Branch taken or condition met\n");
```

## Related functions

- [DbgGetBranchDestination](./DbgGetBranchDestination.md)
- [DbgIsDebugging](./DbgIsDebugging.md)
