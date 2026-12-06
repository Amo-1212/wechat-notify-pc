// clicker.exe <x> <y>：真实鼠标单击屏幕坐标
#include <windows.h>
int main(int argc, char** argv)
{
    if (argc < 3) return 1;
    POINT pt{ atoi(argv[1]), atoi(argv[2]) };
    POINT cur{}; GetCursorPos(&cur);
    SetCursorPos(pt.x, pt.y);
    Sleep(80);
    mouse_event(MOUSEEVENTF_LEFTDOWN, 0, 0, 0, 0);
    Sleep(40);
    mouse_event(MOUSEEVENTF_LEFTUP, 0, 0, 0, 0);
    SetCursorPos(cur.x, cur.y);
    return 0;
}
