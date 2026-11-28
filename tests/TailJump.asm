; A plugin callback that ends in an API call, as /O2 compiles it: a tail jump, so the API's return address is in the
; loader code that called the callback (eventstest, Callers.cpp).

EXTERN TailProbe:PROC

.code

TailJumpCallback PROC
    jmp TailProbe
TailJumpCallback ENDP

END
