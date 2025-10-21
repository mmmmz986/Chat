// client.c
// gcc -O2 -Wall -Wextra -o chat_client client.c -lpthread
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <time.h>
#include <signal.h>
#include <errno.h>
#include <ctype.h>

#include "protocol.h"

// 전역 상태
int  server_socket = -1;
char server_ip[16] = "127.0.0.1";
int  server_port   = DEFAULT_PORT;

// 채팅방
int  current_room  = 0;   // 0=공개
char current_room_name[USERNAME_SIZE] = "";

// 접속 상태
int  logged_in     = 0;
int  connection_active = 1;
pthread_t receive_thread;

int  menu_displayed_once_for_session = 0;
char logged_in_username[USERNAME_SIZE] = "";

// ─── 프로토타입 ───
void* receive_messages(void* arg);
int   connect_to_server(void);
void  send_message(MessageType type, const char* content, const char* target, int room_id, int msgNum);
void  send_chat_message(const char* content);
void  display_menu(void);
void  handle_menu_choice(int choice);
void  handle_login_register_menu(void);
void  handle_user_info_change(void);
void  print_timestamp(void);
void  clear_screen(void);
int   safe_input(char* buf, int size, const char* prompt);
void  signal_handler(int sig);
void  cleanup_client(void);

// ─── 구현 ───
int main(int argc, char* argv[]) {
    signal(SIGINT,  signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGPIPE, SIG_IGN);

    if (argc >= 3) {
        strncpy(server_ip, argv[1], sizeof(server_ip)-1);
        server_port = atoi(argv[2]);
        if (server_port<=0 || server_port>65535) {
            fprintf(stderr,"잘못된 포트. 기본값 사용\n");
            server_port = DEFAULT_PORT;
        }
    } else {
        char port_s[16];
        if (safe_input(server_ip, sizeof(server_ip), "서버 IP (엔터=127.0.0.1): ")==0) strcpy(server_ip,"127.0.0.1");
        if (safe_input(port_s, sizeof(port_s), "서버 포트 (엔터=8080): ")==0) server_port = DEFAULT_PORT;
        else {
            server_port = atoi(port_s);
            if (server_port<=0 || server_port>65535) { printf("포트 오류. 8080 사용\n"); server_port=DEFAULT_PORT; }
        }
    }

    printf("서버 연결 중... (%s:%d)\n", server_ip, server_port);
    if (connect_to_server()!=0) {
        printf("서버 연결 실패\n"); return 1;
    }

    if (pthread_create(&receive_thread,NULL,receive_messages,NULL)!=0){
        perror("recv thread"); cleanup_client(); return 1;
    }

    while (connection_active) {
        while (!logged_in && connection_active) {
            handle_login_register_menu();
        }
        if (!menu_displayed_once_for_session) {
            clear_screen();
            printf("환영합니다! 로그인이 성공했습니다. 채팅을 시작합니다.\n");
            usleep(400000);
            clear_screen();
        }

        while (logged_in && connection_active) {
            if (!menu_displayed_once_for_session) {
                display_menu();
                menu_displayed_once_for_session = 1;
            }
            char line[BUFFER_SIZE];
            printf("> ");
            if (safe_input(line,sizeof(line),NULL)==0) { usleep(100000); continue; }

            if (!strcasecmp(line,"m")) {
                clear_screen();
                menu_displayed_once_for_session = 0;
                continue;
            }

            // 숫자면 메뉴
            int numeric = 1;
            for (size_t i=0;i<strlen(line);i++){ if(!isdigit((unsigned char)line[i])){numeric=0;break;} }
            if (numeric) { 
                int choice = atoi(line);
                handle_menu_choice(choice); 
                if(choice == 3 || choice == 4){
                    printf("\n Enter...");
                    getchar();
                    clear_screen();
                    menu_displayed_once_for_session = 0;
                }
                else{
                    clear_screen(); 
                if (logged_in) 
                    menu_displayed_once_for_session=0;
                }
            }
            else { send_chat_message(line); }
        }
    }

    cleanup_client();
    return 0;
}

int connect_to_server(void) {
    server_socket = socket(AF_INET, SOCK_STREAM, 0);
    if (server_socket<0){ perror("socket"); return -1; }
    struct sockaddr_in a; memset(&a,0,sizeof(a));
    a.sin_family = AF_INET; a.sin_port = htons(server_port);
    if (inet_pton(AF_INET, server_ip, &a.sin_addr) <= 0) { printf("IP 오류: %s\n", server_ip); close(server_socket); return -1; }
    if (connect(server_socket,(struct sockaddr*)&a,sizeof(a))<0) { perror("connect"); close(server_socket); return -1; }
    return 0;
}

void *receive_messages(void *arg) {
    (void)arg;
    Message msg;
    while (connection_active) {
        ssize_t n = recv(server_socket, &msg, sizeof(msg), 0);
        if (n <= 0) {
            if (n==0) { print_timestamp(); printf("서버 연결 종료\n"); }
            else if (errno!=EAGAIN && errno!=EWOULDBLOCK && errno!=EBADF) perror("recv");
            connection_active=0; logged_in=0; break;
        }

        if (msg.type==MSG_LOGIN_SUCCESS) {
            logged_in=1;
            strncpy(logged_in_username, msg.user_id, USERNAME_SIZE-1);
            current_room = 0;
            print_timestamp(); printf("로그인 성공. 사용자: %s\n", logged_in_username);
            continue;
        } else if (msg.type==MSG_LOGIN_FAIL) {
            print_timestamp(); printf("로그인 실패: %s\n", msg.content);
            logged_in=0; continue;
        } else if (msg.type==MSG_REGISTER_SUCCESS) {
            print_timestamp(); printf("회원가입 성공! 로그인하세요.\n");
            continue;
        } else if (msg.type==MSG_ERROR) {
            print_timestamp(); printf("오류: %s\n", msg.content);
            continue;
        }

        if (!logged_in) continue;

        switch (msg.type) {
            case MSG_PUBLIC_CHAT:
                print_timestamp();
                printf("[공개] %s: %s\n", msg.user_id, msg.content);
                break;
            case MSG_CREATE_ROOM:
                print_timestamp();
                printf("%s\n", msg.content);
                break;
            case MSG_JOIN_ROOM: {
                print_timestamp();
                printf("%s\n", msg.content);
                // 간단 파싱 (옵셔널)
                const char* p = strstr(msg.content,"(번호: ");
                if (p) { current_room = atoi(p+strlen("(번호: ")); }
                else    current_room = 0;
                break;
            }
            case MSG_LEAVE_ROOM:
                print_timestamp();
                printf("%s\n", msg.content);
                current_room=0;
                break;
            case MSG_ROOM_CHAT:
                print_timestamp();
                if (msg.room_id>0) printf("[방 %d] %s: %s\n", msg.room_id, msg.user_id, msg.content);
                else               printf("[방 채팅] %s: %s\n",      msg.user_id, msg.content);
                break;
            case MSG_PRIVATE_CHAT:
                print_timestamp();
                printf("%s\n", msg.content);
                break;
            case MSG_LIST_USERS:
                print_timestamp();
                printf("--- 사용자 목록 ---\n%s\n------------------\n", msg.content);
                break;
            case MSG_LIST_ROOMS:
                print_timestamp();
                printf("--- 채팅방 목록 ---\n%s\n------------------\n", msg.content);
                break;
            case MSG_USER_CHANGE_SUCCESS:
                print_timestamp();
                printf("내 정보 변경 성공: %s\n", msg.content);
                if (strlen(msg.user_id)>0) {
                    strncpy(logged_in_username, msg.user_id, USERNAME_SIZE-1);
                    printf("-> 새로운 사용자명: %s\n", logged_in_username);
                }
                break;
            default: /* ignore */ break;
        }
    }
    return NULL;
}

// 메시지 보내기
void send_message(MessageType type, const char* content, const char* target, int room_id, int msgNum) {
    if (!connection_active) 
    { 
        printf("연결 종료 상태\n"); 
        return; 
    }

    Message m; 
    memset(&m,0,sizeof(m));
    m.type = type;
    strncpy(m.user_id, logged_in_username, USERNAME_SIZE-1);
    
    if (content) 
        strncpy(m.content, content, BUFFER_SIZE-1);
    switch (msgNum)
    {
    case 1: // id 저장
        strncpy(m.user_id,  target,  USERNAME_SIZE-1);
        break;
    case 3: // 닉네임 저장
        strncpy(m.nickname,  target,  USERNAME_SIZE-1);
        break;
    case 8: // 방 이름 저장
        strncpy(m.room_name, target, USERNAME_SIZE-1);
    default:
        break;
    }

    m.room_id = room_id;
    m.timestamp = time(NULL);
    if (send(server_socket, &m, sizeof(m), 0) < 0) {
        perror("send");
        if (errno==EPIPE || errno==ECONNRESET) 
            connection_active = 0;
    }
}
void send_chat_message(const char* content) {
    if (strlen(content)==0) 
    { 
        printf("빈 메시지\n"); 
        return; 
    }
    if (current_room==0) 
        send_message(MSG_PUBLIC_CHAT, content, "", 0, 0);
    else                 
        send_message(MSG_ROOM_CHAT,   content, "", current_room, 0);

    time_t now=time(NULL); 
    struct tm*t=localtime(&now);
    printf("[%02d:%02d:%02d] [본인] %s: %s\n", t->tm_hour,
        t->tm_min, t->tm_sec, logged_in_username, content);
    fflush(stdout);
}

// 메뉴 선택
void handle_menu_choice(int choice) {
    char buf[BUFFER_SIZE], target[USERNAME_SIZE];
    switch (choice) {
        case 1: // 방 생성
            if (!safe_input(target,sizeof(target),"생성할 방 이름: ")) 
                break;
            send_message(MSG_CREATE_ROOM, "", target, 0, 8);
            printf("요청 보냄\n"); usleep(300000);
            break;
        case 2: // 방 나가기
            if (current_room>0) send_message(MSG_LEAVE_ROOM, "", "", current_room, 0);
            else printf("이미 공개 채팅방입니다.\n");
            usleep(300000);
            break;
        case 3: // 사용자 목록
            send_message(MSG_LIST_USERS, "", "", 0,0);
            printf("목록 요청\n"); usleep(300000);
            break;
        case 4: // 방 목록
            send_message(MSG_LIST_ROOMS, "", "", 0,0);
            printf("목록 요청\n"); usleep(300000);
            break;
        case 5: // 방 입장
            if (!safe_input(target,sizeof(target),"입장할 방 이름: ")) break;
            send_message(MSG_JOIN_ROOM, "", target, 0, 8);
            printf("입장 요청\n"); usleep(300000);
            break;
        case 6: // 귓속말
            if (!safe_input(target,sizeof(target),"귓속말 대상(닉네임): ")) 
            { 
                printf("대상 필요\n"); 
                break; 
            }
            if (!safe_input(buf,sizeof(buf),"내용: ")) 
            { 
                printf("내용 필요\n"); 
                break; 
            }
            send_message(MSG_PRIVATE_CHAT, buf, target, 0, 3);
            printf("귓속말 전송\n"); 
            usleep(300000);
            break;
        case 7: // 내 정보 변경
            handle_user_info_change();
            break;
        case 8: // 로그아웃
            send_message(MSG_LOGOUT,"","", 0, 0);
            logged_in=0;
            menu_displayed_once_for_session = 0;
            printf("로그아웃됨\n"); usleep(300000);
            break;
        case 9: // 종료
            if (logged_in) send_message(MSG_LOGOUT,"","",0,0);
            connection_active=0; logged_in=0;
            if (server_socket!=-1){ shutdown(server_socket,SHUT_RDWR); close(server_socket); server_socket=-1; }
            break;
        default:
            printf("잘못된 선택\n"); usleep(200000);
            break;
    }
}

// 로그인 메뉴
void handle_login_register_menu(void) {
    printf("╔══════════════════════════════════════╗\n");
    printf("║  1. 로그인   2. 회원가입   3. 종료   ║\n");
    printf("╚══════════════════════════════════════╝\n");
    printf("선택: ");

    char s[16];
    if (!fgets(s,sizeof(s),stdin)) return;
    int choice = atoi(s);

    char id[USERNAME_SIZE], pw[PASSWORD_SIZE], nickname[USERNAME_SIZE];

    if (choice==1) {
        printf("\n[로그인]\n");
        if (!safe_input(id,sizeof(id),"ID: ")) { printf("ID 필요\n"); return; }
        if (!safe_input(pw,sizeof(pw),"비밀번호: ")) { printf("비밀번호 필요\n"); return; }
        Message m={0}; m.type=MSG_LOGIN;
        strncpy(m.user_id,id,USERNAME_SIZE-1);
        strncpy(m.password,pw,PASSWORD_SIZE-1);
        send(server_socket,&m,sizeof(m),0);
        printf("⏳ 로그인 중...\n");
        usleep(400000);
    } else if (choice==2) {
        printf("\n[회원가입]\n");
        if (!safe_input(id,sizeof(id),"사용할 ID(3+): ")) { printf("ID 필요\n"); return; }
        if (strlen(id)<3){ printf("ID는 3글자 이상\n"); return; }
        if (!safe_input(pw,sizeof(pw),"사용할 비밀번호(3+): ")) { printf("비밀번호 필요\n"); return; }
        if (strlen(pw)<3){ printf("비밀번호는 3글자 이상\n"); return; }
        if(!safe_input(nickname, sizeof(nickname),"사용할 닉네임(3+): ")){printf("닉네임 필요\n"); return;}
        if (strlen(id)<3){ printf("닉네임은 3글자 이상\n"); return; }
        Message m={0}; m.type=MSG_REGISTER;
        strncpy(m.user_id,id,USERNAME_SIZE-1);
        strncpy(m.password,pw,PASSWORD_SIZE-1);
        strncpy(m.nickname,nickname,USERNAME_SIZE-1);
        send(server_socket,&m,sizeof(m),0);
        printf("계정 생성 중...\n");
        usleep(400000);
    } else if (choice==3) {
        connection_active=0; logged_in=0; cleanup_client(); exit(0);
    } else {
        printf("1~3 선택\n");
    }
}
// 회원정보 변경
void handle_user_info_change(void) {
    char curpw[PASSWORD_SIZE], newid[USERNAME_SIZE], newpw[PASSWORD_SIZE];
    Message m={0}; 
    m.type=MSG_USER_CHANGE;
    strncpy(m.user_id, logged_in_username, USERNAME_SIZE-1);

    printf("════════ 내 정보 변경 ════════\n");
    if (!safe_input(curpw,sizeof(curpw),"현재 비밀번호: ")) { printf("현재 비밀번호 필요\n"); return; }
    if (!safe_input(newid,sizeof(newid),"새 ID(미변경 엔터): ")) strcpy(newid,"");
    if (!safe_input(newpw,sizeof(newpw),"새 비밀번호(미변경 엔터): ")) strcpy(newpw,"");

    strncpy(m.password, curpw, PASSWORD_SIZE-1);
    if (strlen(newid)>0) strncpy(m.new_user_id,newid,USERNAME_SIZE-1);
    if (strlen(newpw)>0) strncpy(m.new_password,newpw,PASSWORD_SIZE-1);

    if (send(server_socket,&m,sizeof(m),0)==-1) perror("send (MSG_USER_CHANGE)");
    else printf("변경 요청 전송\n");
    usleep(400000);
}
// 메인메뉴 출력
void display_menu(void) {
    time_t now=time(NULL); struct tm*t=localtime(&now);
    printf("\n--- 현재 상태 ---\n");
    printf("[%02d:%02d:%02d] (현재 방: %s%s)\n",
        t->tm_hour,t->tm_min,t->tm_sec,
        current_room==0?"공개":"개별/그룹", current_room>0?"":"");
    if (current_room>0) printf("현재 채팅방 ID: %d\n", current_room);
    printf("═══════════════════════════════════════════════════════════════════\n");
    printf(" [1] 채팅방 생성\n");
    printf(" [2] 채팅방 나가기\n");
    printf(" [3] 사용자 목록 보기\n");
    printf(" [4] 채팅방 목록 보기\n");
    printf(" [5] 채팅방 입장\n");
    printf(" [6] 귓속말 보내기\n");
    printf(" [7] 사용자 정보 변경 (ID/비밀번호)\n");
    printf(" [8] 로그아웃\n");
    printf(" [9] 프로그램 종료\n");
    printf(" [m] 메뉴 다시 보기\n");
    printf("═══════════════════════════════════════════════════════════════════\n");
}

void print_timestamp(void) {
    time_t now=time(NULL); struct tm*t=localtime(&now);
    printf("[%02d:%02d:%02d] ", t->tm_hour,t->tm_min,t->tm_sec);
}

void clear_screen(void) {
#ifdef _WIN32
    system("cls");
#else
    system("clear");
#endif
}

int safe_input(char* buf, int size, const char* prompt) {
    if (prompt) { printf("%s", prompt); fflush(stdout); }
    if (!fgets(buf,size,stdin)) return 0;
    buf[strcspn(buf,"\n")]=0;
    return (int)strlen(buf);
}

void signal_handler(int sig) {
    (void)sig;
    printf("\n클라이언트 종료 신호 수신\n");
    cleanup_client();
    exit(0);
}

void cleanup_client(void) {
    connection_active = 0;
    if (receive_thread) pthread_join(receive_thread,NULL);
    if (server_socket!=-1){ close(server_socket); server_socket=-1; }
    printf("채팅 프로그램 종료\n");
}
