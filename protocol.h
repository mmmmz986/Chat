#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <time.h>

#define DEFAULT_PORT   8080
#define MAX_CLIENTS    100
#define BUFFER_SIZE    1024
#define USERNAME_SIZE  50
#define PASSWORD_SIZE  100

typedef enum {
    MSG_REGISTER = 1,
    MSG_REGISTER_SUCCESS,
    MSG_LOGIN,
    MSG_LOGIN_SUCCESS,
    MSG_LOGIN_FAIL,
    MSG_PUBLIC_CHAT,
    MSG_PRIVATE_CHAT,
    MSG_CREATE_ROOM,
    MSG_JOIN_ROOM,
    MSG_LEAVE_ROOM,
    MSG_ROOM_CHAT,
    MSG_LIST_USERS,
    MSG_LIST_ROOMS,
    MSG_USER_JOIN,
    MSG_USER_LEAVE,
    MSG_ERROR,
    MSG_DUPLICATE_IP,
    MSG_LOGOUT,
    MSG_DELETE_ROOM,
    MSG_USER_CHANGE,
    MSG_USER_CHANGE_SUCCESS
} MessageType;

typedef struct {
    MessageType type;
    char user_id[USERNAME_SIZE]; // 1. 발신자 ID (로그인된 사용자)
    char password[PASSWORD_SIZE]; // 2. 로그인/회원가입/정보변경: 현재 비밀번호
    char nickname[USERNAME_SIZE]; // 3. 귓속말 대상/방이름 등
    char content[BUFFER_SIZE]; // 4. 메시지 본문

    // 사용자 정보 변경
    char new_user_id[USERNAME_SIZE]; // 5. 새로운 ID
    char new_password[PASSWORD_SIZE]; // 6. 새로운 비밀번호

    int  room_id;                    // 7. 방 번호 / 0=공개방, >0 개인/그룹 방
    char room_name[USERNAME_SIZE]; // 8. 방 이름

    time_t timestamp; // 9. 시간
} Message;

#endif // PROTOCOL_H
