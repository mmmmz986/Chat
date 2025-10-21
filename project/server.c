// server.c
#include <stdio.h>
#include <string.h>
#include <stdlib.h> // malloc, free, exit, rand
#include <unistd.h> // read, write, close, sleep
#include <pthread.h> // pthread_create, join, mutex_, detach
#include <sys/socket.h> // socket, bind, listen, accept, connect, send, recv
#include <netinet/in.h> // sockaddr_in, htons, htonl
#include <arpa/inet.h> // inet_ntop, pton
#include <mysql/mysql.h> // mysql_init, real_connect, close, query, store_result, fetch_row, free_result 등
#include <openssl/sha.h> // 암호해시
#include <time.h>
#include <signal.h>
#include <errno.h>

#include "protocol.h" // 애플리케이션 프로토콜

// =================== DB 연결 정보 ===================
#define DB_HOST     "127.0.0.1"
#define DB_USER     "root"
#define DB_PASS     "1234"
#define DB_NAME     "chat_db"
#define DB_PORT     3306
#define DB_SOCKET   NULL
#define DB_CLIENT_FLAGS 0
// ===================================================

typedef struct {
    int socket;
    char user_id[USERNAME_SIZE];      // 사용자 ID
    char nickname[USERNAME_SIZE];      // nickname
    char ip_address[INET_ADDRSTRLEN]; // IP 주소
    int  room_id;                      // 0 == 공개
    int  logged_in;                    // 0 == 비로그인
    int  user_pk_id;                   // DB의 user.pk_id
    pthread_t thread;
} Client;

// 전역 변수 선언
int server_socket = -1; // 비연결됨
Client clients[MAX_CLIENTS]; // CLient형 배열 생성
pthread_mutex_t clients_mutex = PTHREAD_MUTEX_INITIALIZER; // 락용(뮤텍스용) 변수
MYSQL *conn = NULL; // MySQL 변수
int g_public_chat_room_id = -1; // 공개 채팅방 여부(없음: -1)

// 함수 선언
// 클라이언트 스레드
void *handle_client(void *arg);
// 메시지 전송
void send_message_to_client(int client_index, MessageType type, const char* content, const char* sender, int room_id);
void broadcast_message(MessageType type, const char* content, const char* sender, int exclude_client, int room_id);
// 종료관련
void signal_handler(int sig);
void cleanup_server(void);
void remove_client(int client_index);
// DB
void db_connect(void);
void db_disconnect(void);
void hash_password_sha256(const char* password, char* out_hex);
int  db_load_public_chat_room_id(void);
int  db_register_user(const char* user_id, const char* passhash, const char* nickname);
int  db_authenticate_user(const char* user_id, const char* passhash, int* pk_id_out, char* nickname_out);
int  db_update_user_info(int user_pk_id, const char* new_username, const char* new_passhash);
int  db_create_room(const char* room_name, int room_type, int creator_pk_id, int* room_id_out);
int  db_join_chatroom_user(const char* room_name, int user_pk_id, int* room_id);
int  db_leave_chatroom_user(int room_id, int user_pk_id);
int  db_insert_chat_message(int room_id, int sender_pk_id, const char* content);

// 구현
// 메인 스레드
int main(int argc, char* argv[]) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <port>\n", argv[0]);
        return 1;
    }
    int port = atoi(argv[1]);
    if (port <= 0 || port > 65535) {
        fprintf(stderr, "Invalid port: %s\n", argv[1]);
        return 1;
    }

    // 안전한 종료를 위한 signal -> signal_handler로 분기
    signal(SIGINT,  signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGPIPE, SIG_IGN);

    // 클라이언트 배열 초기화
    for (int i=0;i<MAX_CLIENTS;i++) {
        clients[i].socket   = -1;
        clients[i].logged_in= 0;
        clients[i].room_id  = 0;
        clients[i].user_id[0] = 0;
        clients[i].nickname[0] = 0;
        clients[i].ip_address[0]=0;
        clients[i].user_pk_id=0;
    }

    // 서버 소켓 => Listen
    server_socket = socket(AF_INET, SOCK_STREAM, 0);
    if (server_socket < 0) { perror("socket"); exit(1); }

    int opt = 1;
    setsockopt(server_socket, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr; memset(&addr,0,sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (bind(server_socket, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(server_socket);
        return 1;
    }
    if (listen(server_socket, MAX_CLIENTS) < 0) {
        perror("listen");
        close(server_socket);
        return 1;
    }

    // DB 연결 -> 관리자 계정/공개 채팅방 초기화
    db_connect();
    if (db_load_public_chat_room_id() != 0) {
        fprintf(stderr, "공개 채팅방(room_type=0) 없음. 초기화 중...\n");

        // 관리자 계정 생성
        // 비밀번호 해시
        char passhash[SHA256_DIGEST_LENGTH*2+1];
        hash_password_sha256("1234", passhash);
        // 관리자 계정 있는지
        if (mysql_query(conn, "SELECT pk_id FROM user WHERE id='admin' LIMIT 1")) {
        fprintf(stderr, "[DB] 관리자 계정 확인 실패: %s\n", mysql_error(conn));
        cleanup_server();
        return 1;
        }

        // 행의 수가 있다면 관리자 계정이 있다
        MYSQL_RES* res = mysql_store_result(conn);
        int admin_exists = 0;
        if (res && mysql_num_rows(res) > 0)
            admin_exists = 1;
        if (res) 
            mysql_free_result(res);

        // 계정이 없다면 생성하고, 있다면 pk_id만 가져온다
        int admin_pk = 1;
        if (!admin_exists) {
            char q1[512];
            snprintf(q1, sizeof(q1),
                     "INSERT INTO user (pk_id, id, password, nickname, created_at) "
                     "VALUES (1, 'admin', '%s', '관리자', %ld)",
                     passhash, (long)time(NULL));
            if (mysql_query(conn, q1)) {
                fprintf(stderr, "[DB] 관리자 계정 생성 실패: %s\n", mysql_error(conn));
                cleanup_server();
                return 1;
            }
            fprintf(stderr, "[INIT] 관리자 계정(admin) 생성 완료.\n");
        } else {
            // 이미 admin이 있으면 pk_id를 불러옴
            if (mysql_query(conn, "SELECT pk_id FROM user WHERE id='admin' LIMIT 1") == 0) {
                MYSQL_RES* r2 = mysql_store_result(conn);
                if (r2) {
                    MYSQL_ROW row = mysql_fetch_row(r2);
                    if (row) admin_pk = atoi(row[0]);
                    mysql_free_result(r2);
                }
            }
        }

        // 공개 채팅방 생성
        char q2[512];
        snprintf(q2, sizeof(q2),
                "INSERT INTO chatroom (room_id, room_name, room_type, creator_id, created_at) "
                "VALUES (1, 'PublicChatRoom', 0, %d, %ld)",
                admin_pk, (long)time(NULL));
        if(mysql_query(conn, q2)){
            fprintf(stderr, "[DB] 공개 채팅방 생성 실패: %s\n", mysql_error(conn));
            cleanup_server();
            return -1;
        }
        fprintf(stderr, "[INIT] 공개 채팅방(PublicChatRoom) 생성 완료.\n");

        // 공개 채팅방 불러오기
        if (db_load_public_chat_room_id() != 0) {
            fprintf(stderr, "[ERROR] 공개 채팅방 로드 실패.\n");
            cleanup_server();
            return 1;
        }
    }

    // 시작 출력문
    printf("════════ 채팅 서버 시작 (port %d) ═════════\n", port);

    // 서버 Accept 무한루프
    while (1) {
        struct sockaddr_in cli; 
        socklen_t clen = sizeof(cli);

        int cfd = accept(server_socket, (struct sockaddr*)&cli, &clen);
        if (cfd < 0) { 
            if (errno==EINTR) continue;
            perror("accept");
            continue;
        }

        // 클라이언트 IP 추출
        char ip[INET_ADDRSTRLEN]; 
        inet_ntop(AF_INET, &cli.sin_addr, ip, sizeof(ip));

        // 클라이언트 배열 탐색(락)
        pthread_mutex_lock(&clients_mutex);
        int slot = -1;
        for (int i=0;i<MAX_CLIENTS;i++) {
            if (clients[i].socket == -1) {
                slot = i;
                break;
            }
        }
        pthread_mutex_unlock(&clients_mutex);

        // 서버가 가득 찬 경우 => Message 전송 => 클라이언트 연결 종료
        if (slot == -1) {
            Message reject = {0};
            reject.type = MSG_ERROR;
            snprintf(reject.content, sizeof(reject.content),
                     "서버가 가득 찼습니다.");
            send(cfd, &reject, sizeof(reject), 0);
            close(cfd);
            continue;
        }

        // 클라이언트 배열 초기화
        pthread_mutex_lock(&clients_mutex);
        clients[slot].socket = cfd;
        strncpy(clients[slot].ip_address, ip, sizeof(clients[slot].ip_address)-1);
        clients[slot].logged_in = 0;
        clients[slot].room_id = 0;
        pthread_mutex_unlock(&clients_mutex);

        // 서브 스레드 시작
        int *pidx = malloc(sizeof(int));
        *pidx = slot;
        if (pthread_create(&clients[slot].thread, NULL, handle_client, pidx)!=0) {
            perror("pthread_create");
            free(pidx);
            pthread_mutex_lock(&clients_mutex);
            clients[slot].socket = -1;
            pthread_mutex_unlock(&clients_mutex);
            close(cfd);
            continue;
        }
        // 서브 스레드 종료
        pthread_detach(clients[slot].thread);
    }
    return 0;
}

// 서브 스레드
void *handle_client(void *arg) {
    int client_index = *(int*)arg; 
    free(arg);
    Message msg;

    // 수신 => 처리 함수 분기
    while (1) {
        // 수신
        ssize_t n = recv(clients[client_index].socket, &msg, sizeof(msg), 0);
        // 수신이 없는 경우
        if (n <= 0) {
            // 퇴장 브로드캐스트
            if (clients[client_index].logged_in) {
                if (clients[client_index].room_id > 0) {
                    broadcast_message(MSG_ROOM_CHAT, "퇴장", clients[client_index].nickname, client_index, clients[client_index].room_id);
                } else {
                    broadcast_message(MSG_PUBLIC_CHAT,"퇴장", clients[client_index].nickname, client_index, 0);
                }
            }
            // 클라이언트 정리
            remove_client(client_index);
            break;
        }
        // 메시지 타입별 처리함수 분기
        switch (msg.type) {
            // 회원가입
            case MSG_REGISTER: {
                // 패스워드 암호화
                char passhash[SHA256_DIGEST_LENGTH*2+1];
                hash_password_sha256(msg.password, passhash);

                // 유저 정보를 가지고 등록
                int r = db_register_user(msg.user_id, passhash, msg.nickname);
                // 결과에 따른 메시지 전송
                if (r==0) { // 성공
                    send_message_to_client(client_index, MSG_REGISTER_SUCCESS, "회원가입 성공!", "서버", 0);
                } else if (r==-2) { // 중복
                    send_message_to_client(client_index, MSG_ERROR, "이미 존재하는 ID입니다.", "서버", 0);
                } else { // 실패
                    send_message_to_client(client_index, MSG_ERROR, "회원가입 중 오류", "서버", 0);
                }
                break;
            }
            // 로그인
            case MSG_LOGIN: {
                // 이미 동일 ID 로그인/동일 IP 체크는 accept단계에서 IP만 했음
                char passhash[SHA256_DIGEST_LENGTH*2+1];
                hash_password_sha256(msg.password, passhash);

                int pk = -1; 
                char nick[USERNAME_SIZE] = {0};
                // 로그인 결과가 성공적이라면(1이라면)
                if (db_authenticate_user(msg.user_id, passhash, &pk, nick) == 1) {

                    pthread_mutex_lock(&clients_mutex);
                    clients[client_index].logged_in = 1; // 로그인 상태
                    clients[client_index].user_pk_id = pk; // pk_id 초기화
                    strncpy(clients[client_index].user_id, msg.user_id, USERNAME_SIZE-1); // id 초기화
                    strncpy(clients[client_index].nickname, nick, USERNAME_SIZE-1); // 닉네임 초기화
                    pthread_mutex_unlock(&clients_mutex);
                    
                    // 해당 클라이언트에게만 로그인 성공 메시지 전송
                    send_message_to_client(client_index, MSG_LOGIN_SUCCESS, "로그인 성공!", clients[client_index].user_id, 0);

                    // 모든 클라이언트에게 접속 상태 메시지 브로드캐스트
                    char join_msg[BUFFER_SIZE];
                    snprintf(join_msg, sizeof(join_msg), "🗣️ %s님이 접속했습니다.", clients[client_index].nickname);
                    broadcast_message(MSG_USER_JOIN, join_msg, "서버", client_index, 0);
                } else {
                    // 해당 클라이언트에게만 전송
                    send_message_to_client(client_index, MSG_LOGIN_FAIL, "잘못된 사용자명 또는 비밀번호", "서버", 0);
                }
                break;
            }
            // 로그아웃
            case MSG_LOGOUT: {
                if (clients[client_index].logged_in) {
                    if (clients[client_index].room_id > 0) {
                        // DB에서 삭제
                        db_leave_chatroom_user(clients[client_index].room_id, clients[client_index].user_pk_id);
                    }
                    clients[client_index].logged_in = 0; // 비로그인
                    clients[client_index].room_id   = 0; // 공개 채팅방으로
                }
                send_message_to_client(client_index, MSG_ERROR, "로그아웃 되었습니다.", "서버", 0);
                break;
            }
            // 회원정보 변경
            case MSG_USER_CHANGE: {
                if (!clients[client_index].logged_in) {
                    send_message_to_client(client_index, MSG_ERROR, "로그인 필요", "서버", 0);
                    break;
                }
                
                // 기존 비밀번호 확인
                char curhash[SHA256_DIGEST_LENGTH*2+1];
                hash_password_sha256(msg.password, curhash);
                
                // 인증(authenticate)이 되었거나, 인증이 되었지만 클라이언트의 pk_id와 DB의 pk_id가 다른 경우 실패
                int pkchk = -1; 
                char tmpnick[USERNAME_SIZE];
                if (db_authenticate_user(clients[client_index].user_id, curhash, &pkchk, tmpnick) != 1
                    || pkchk != clients[client_index].user_pk_id) {
                    send_message_to_client(client_index, MSG_ERROR, "변경 실패", "서버", 0);
                    break;
                }

                // 새로운 아이디, 비밀번호
                const char* new_id = strlen(msg.new_user_id) > 0 ? msg.new_user_id : NULL;
                char newpasshash[SHA256_DIGEST_LENGTH*2+1]; 
                const char* newph = NULL;
                if (strlen(msg.new_password)>0) {
                    hash_password_sha256(msg.new_password, newpasshash);
                    newph = newpasshash;
                }
                if (!new_id && !newph) { // 둘 다 NULL인 경우
                    send_message_to_client(client_index, MSG_ERROR, "변경할 내용이 없습니다.", "서버", 0);
                    break;
                }

                // DB에 유저정보 업데이트
                int ur = db_update_user_info(clients[client_index].user_pk_id, new_id, newph);
                if (ur==0) { // 성공시
                    if (new_id) { // 클라이언트 구조체의 id를 변경
                        pthread_mutex_lock(&clients_mutex);
                        strncpy(clients[client_index].user_id, new_id, USERNAME_SIZE-1);
                        pthread_mutex_unlock(&clients_mutex);
                    }

                    // 메시지 구조체를 초기화
                    Message ok = {0};
                    ok.type = MSG_USER_CHANGE_SUCCESS;
                    strncpy(ok.content, "정보가 변경되었습니다.", sizeof(ok.content)-1);
                    if (new_id) 
                        strncpy(ok.user_id, new_id, USERNAME_SIZE-1);

                    // 메시지 전송
                    send(clients[client_index].socket, &ok, sizeof(ok), 0);
                } else if (ur==-2) {
                    send_message_to_client(client_index, MSG_ERROR, "새 ID가 이미 존재합니다.", "서버", 0);
                } else {
                    send_message_to_client(client_index, MSG_ERROR, "DB 오류로 실패", "서버", 0);
                }
                break;
            }
            // 공개채팅
            case MSG_PUBLIC_CHAT: {
                if (!clients[client_index].logged_in) 
                    break;

                if (g_public_chat_room_id == -1) { // 공개 채팅방이 없다면
                    fprintf(stderr, "[경고] 공개 채팅방이 없습니다. 메시지 무시.\n");
                    break;
                }

                // DB에 채팅 메시지를 INSERT
                db_insert_chat_message(g_public_chat_room_id, clients[client_index].user_pk_id, msg.content);
                // 모든 클라이언트들에게 브로드캐스트(client_index는 제외됨)
                broadcast_message(MSG_PUBLIC_CHAT, msg.content, clients[client_index].nickname, client_index, 0);
                break;
            }
            // 귓속말
            case MSG_PRIVATE_CHAT: {
                if (!clients[client_index].logged_in) {
                    send_message_to_client(client_index, MSG_ERROR, "로그인 후 이용", "서버", 0);
                    break;
                }

                // 접속 중인 모든 클라이언트 닉네임과 귓속말을 하기위해 수신받은 닉네임을 비교
                int target = -1;
                pthread_mutex_lock(&clients_mutex);
                for (int i=0;i<MAX_CLIENTS;i++) {
                    if (clients[i].socket != -1 && clients[i].logged_in &&
                        // 대소문자를 구분하지 않는 문자열 비교
                        strcasecmp(clients[i].nickname, msg.nickname)==0) 
                        {
                            target = i; 
                            break; 
                        }
                }
                pthread_mutex_unlock(&clients_mutex);

                if (target != -1) { // target이 정해졌다면
                    char buf[BUFFER_SIZE+USERNAME_SIZE+20];
                    snprintf(buf,sizeof(buf),"[귓속말] %s: %s", 
                    clients[client_index].nickname, msg.content);
                    
                    // 귓속말 대상자에게 전송
                    send_message_to_client(target, MSG_PRIVATE_CHAT, buf, 
                        clients[client_index].nickname, 0);
                    // 귓속말 전송자에게 결과 전송
                    send_message_to_client(client_index, MSG_PRIVATE_CHAT, 
                        "귓속말 전송 완료", "서버", 0);
                } else {
                    // 귓속말 전송자에게 결과 전송
                    send_message_to_client(client_index, MSG_ERROR, 
                        "대상(ID)을 찾을 수 없음/오프라인", "서버", 0);
                }
                break;
            }
            // 방 만들기
            case MSG_CREATE_ROOM: {
                if (!clients[client_index].logged_in) 
                { 
                    send_message_to_client(client_index, MSG_ERROR, "로그인 필요", "서버", 0); 
                    break; 
                }

                int new_room=0;
                int r = db_create_room(msg.room_name, 1, clients[client_index].user_pk_id, &new_room);
                if (r==0) { // 성공
                    char s[200]; 
                    snprintf(s,sizeof(s),"채팅방 '%s' (번호: %d) 생성", msg.room_name, new_room);
                    send_message_to_client(client_index, MSG_CREATE_ROOM, s, "서버", new_room);
                } else if (r==-2) { // 중복
                    send_message_to_client(client_index, MSG_ERROR, "동일한 방 이름이 존재", "서버", 0);
                } else { // 실패
                    send_message_to_client(client_index, MSG_ERROR, "채팅방 생성 실패(DB)", "서버", 0);
                }

                break;
            }
            // 방 참가
            case MSG_JOIN_ROOM: {
                if (!clients[client_index].logged_in) 
                { 
                    send_message_to_client(client_index, MSG_ERROR, "로그인 필요", "서버", 0); 
                    break; 
                }

                // 유효성 확인 + 이름 조회
                char q[256]; // 쿼리 버퍼
                MYSQL_RES* res; 
                MYSQL_ROW row;

                snprintf(q,sizeof(q),"SELECT room_id FROM chatroom WHERE room_name='%s'", msg.room_name);
                // 쿼리 실행, 결과 저장, 행도 있다면 방이 있다는 것
                if (mysql_query(conn,q)==0 && (res=mysql_store_result(conn)) && mysql_num_rows(res)>0) {
                    // 결과의 한 행을 저장
                    row = mysql_fetch_row(res);
                    // rname에 roomname을 저장
                    const char* rname = row[0];
                    int jr = db_join_chatroom_user(msg.room_name, clients[client_index].user_pk_id, &msg.room_id);
                    mysql_free_result(res);
                    
                    if (jr==0) { // 성공했다면
                        pthread_mutex_lock(&clients_mutex);
                        clients[client_index].room_id = msg.room_id; // 방을 변경
                        pthread_mutex_unlock(&clients_mutex);

                        char s[200]; 
                        snprintf(s,sizeof(s),"채팅방 '%s' (번호: %d)에 입장", rname, msg.room_id);
                        send_message_to_client(client_index, MSG_JOIN_ROOM, s, "서버", msg.room_id);
                    } else if (jr==-2) { // 중복된 경우
                        send_message_to_client(client_index, MSG_ERROR, "이미 해당 방에 입장 중", "서버", 0);
                    } else { // 실패한 경우
                        send_message_to_client(client_index, MSG_ERROR, "채팅방 입장 실패(DB)", "서버", 0);
                    }
                } 
                else { // 방이 없는 경우
                    if (res) 
                        mysql_free_result(res);
                    send_message_to_client(client_index, MSG_ERROR, "존재하지 않는 채팅방", "서버", 0);
                }
                break;
            }
            // 방 나가기
            case MSG_LEAVE_ROOM: {
                if (!clients[client_index].logged_in) 
                {
                    send_message_to_client(client_index, MSG_ERROR, "로그인 필요", "서버", 0); 
                    break; 
                }

                int rid = clients[client_index].room_id;
                if (rid == 0) // 공개채팅방(0)이라면
                { 
                    send_message_to_client(client_index, MSG_ERROR, "이미 공개 채팅방입니다 !", "서버", 0); 
                    break; 
                }

                // 방에서 삭제하기
                int r = db_leave_chatroom_user(rid, clients[client_index].user_pk_id);
                if (r==0) { // 성공
                    pthread_mutex_lock(&clients_mutex);
                    clients[client_index].room_id = 0; // 공개 채팅방(0)으로 초기화
                    pthread_mutex_unlock(&clients_mutex);

                    char s[200]; 
                    snprintf(s,sizeof(s),"공개 채팅방으로 이동", rid);
                    send_message_to_client(client_index, MSG_LEAVE_ROOM, s, "서버", 0); // 결과 전송
                } else { // 실패
                    send_message_to_client(client_index, MSG_ERROR, "채팅방 퇴장 실패(DB)", "서버", 0);
                }
                break;
            }
            // 방 채팅
            case MSG_ROOM_CHAT: {
                // 로그인도 안되어있고, 어떤 채팅방에도 없다면
                if (!clients[client_index].logged_in || clients[client_index].room_id <= 0) 
                {
                    send_message_to_client(client_index, MSG_ERROR, "전송 실패", "서버", 0);
                    break;
                }

                // DB에 채팅 메시지 저장
                db_insert_chat_message(clients[client_index].room_id, clients[client_index].user_pk_id, msg.content);

                // 모든 클라이언트에게 브로드캐스트(client_index는 제외)
                broadcast_message(MSG_ROOM_CHAT, msg.content, clients[client_index].nickname, client_index, clients[client_index].room_id);
                break;
            }
            // 유저 리스트
            case MSG_LIST_USERS: {
                if (!clients[client_index].logged_in) 
                    break;

                char body[BUFFER_SIZE*4]=""; // 버퍼 중 body
                char q[BUFFER_SIZE]; // 쿼리 버퍼
                MYSQL_RES* res=NULL; // mysql 결과
                MYSQL_ROW row; // mysql 행

                // id 기준으로 오름차순으로 정렬하여 user 테이블의 id, nicknam, pk_id를 선택
                snprintf(q,sizeof(q),"SELECT id, nickname, pk_id FROM user ORDER BY id ASC");
                // 쿼리가 성공했고, 결과가 잘 저장되었다면
                if (mysql_query(conn,q) == 0 && (res = mysql_store_result(conn))) {
                    // 행의 개수(num_rows)를 메시지와 바인딩하여 body에 print
                    snprintf(body, sizeof(body), "총 %lld명 등록\n", mysql_num_rows(res));
                    strcat(body,"───────────────────────────────────────────────\n");
                    
                    int online_total = 0;

                    pthread_mutex_lock(&clients_mutex);
                    while ((row = mysql_fetch_row(res)) != NULL) { // 결과의 인덱스 0부터 한 행씩 증가시키며 반복
                        const char* uid = row[0]; // 행의 0번째 열(id)
                        const char* nn = row[1]; // 행의 1번째 열(nickname)
                        int pk = atoi(row[2]); // 행의 2번째 열(pk_id)

                        int is_on = 0; // 접속 중인 인원
                        char where[32]="";
                        for (int i=0; i<MAX_CLIENTS; i++){
                            if (clients[i].socket != -1 && clients[i].logged_in && clients[i].user_pk_id == pk){
                                is_on = 1;
                                online_total++;
                                if (clients[i].room_id == 0) // 공개 채팅방이라면
                                    strcpy(where,"");
                                else // 그 외엔 where에 방 번호 바인딩 후 print
                                    snprintf(where, sizeof(where), "방 %d", clients[i].room_id);
                                break;
                            }
                        }

                        char line[256];
                        // ID는 uid로 15칸 오른쪽 정렬, 닉네임은 nn으로 15칸 오른쪽 정렬, 
                        // is_on이 1이라면 온라인과 위치출력, 아니라면 오프라인만 출력
                        snprintf(line, sizeof(line), "👤 ID: %-15s | 닉네임: %-15s | %s%s\n",
                                uid, nn, is_on ? "🟢 온라인 " : "🔴 오프라인", is_on ? where : "");

                        // body의 전체 크기보다 body + line의 문자열 길이가 더 작다면 body에 line을 붙이고
                        if (strlen(body)+strlen(line) < sizeof(body)-1)
                            strcat(body,line);
                        // 너무 길면 일부만 표시
                        else 
                        {
                            strcat(body,"...\n(일부만 표시)\n"); 
                            break; 
                        }
                    }
                    pthread_mutex_unlock(&clients_mutex);

                    mysql_free_result(res); // 결과 해제

                    char head[96]; // 메시지 중 head
                    snprintf(head, sizeof(head), "총 %d명 접속 중\n", online_total); // 접속 중 인원 바인딩 후 print


                    char out[sizeof(body)+128];  // 최종 출력 버퍼
                    snprintf(out,sizeof(out),"%s%s", head, body); // head와 body를 이어 붙여 out에 print

                    // 전송
                    send_message_to_client(client_index, MSG_LIST_USERS, out, "서버", 0);
                } else {
                    if (res) 
                        mysql_free_result(res);
                    send_message_to_client(client_index, MSG_ERROR, "사용자 목록 조회 실패", "서버", 0);
                }
                break;
            }
            // 방 리스트
            case MSG_LIST_ROOMS: {
                if (!clients[client_index].logged_in) 
                    break;
                
                char q[BUFFER_SIZE*2]; // 쿼리 버퍼
                // chatroom을 별칭 c로, chatroom_user를 별칭 cu로 두고
                // 먼저 c.room_id를 기준으로 오름차순으로 정렬해 c.room_id와 c.room_name을 그룹화,
                // c 테이블을 기준으로 하여 c.room_id와 cu.room_id가 같은 경우의
                // c.room_id, c.room_name와 cu.user_id의 개수를 출력.
                snprintf(q,sizeof(q),
                        "SELECT c.room_id, c.room_name, COUNT(cu.user_id) "
                        "FROM chatroom c LEFT JOIN chatroom_user cu ON c.room_id=cu.room_id "
                        "GROUP BY c.room_id, c.room_name ORDER BY c.room_id ASC");
                if (mysql_query(conn,q) != 0) {
                    send_message_to_client(client_index, MSG_ERROR, "채팅방 목록 조회 실패", "서버", 0);
                    break;
                }

                MYSQL_RES* res=mysql_store_result(conn);
                if (!res)
                { 
                    send_message_to_client(client_index, MSG_ERROR, "결과 저장 실패", "서버", 0); 
                    break; 
                }
                
                // 행 수를 확인후 없다면
                if (mysql_num_rows(res) == 0) {
                    char body[128];
                    strcpy(body, "현재 생성된 채팅방이 없습니다.");
                    send_message_to_client(client_index, MSG_LIST_ROOMS, body, "서버", 0);
                    mysql_free_result(res); // 결과해제
                    break;
                }

                char body[BUFFER_SIZE*4]=""; // 메시지 바디
                snprintf(body,sizeof(body),"총 %lld개 채팅방 활성\n", mysql_num_rows(res));
                strcat(body,"───────────────────────────────────────────────\n");

                // 행 반복하며 채팅방 정보 출력
                MYSQL_ROW row;
                while ((row = mysql_fetch_row(res)) != NULL) {
                    int rid = atoi(row[0]); // chatroom의 room_id
                    const char* rn = row[1]; // chatroom의 room_name
                    int cnt = atoi(row[2]); // charoom_user의 user_id 수

                    char line[160]; snprintf(line,sizeof(line),"방 %-5d | 이름: %-20s | 접속자: %d명\n", rid, rn, cnt);

                    if (strlen(body)+strlen(line) < sizeof(body)-1) 
                        strcat(body,line);
                    else 
                    { 
                        strcat(body,"...\n(일부만 표시)\n"); 
                        break; 
                    }
                }
                mysql_free_result(res); // 결과 해제

                send_message_to_client(client_index, MSG_LIST_ROOMS, body, "서버", 0);
                break;
            }
            default:
                // 무시
                break;
        }
    }
    return NULL;
}

void send_message_to_client(int client_index, MessageType type, const char* content, const char* sender, int room_id) {
    // 범위 밖인 경우
    if (client_index<0 || client_index>=MAX_CLIENTS)
        return;
    // 소켓이 닫혀있는 경우
    if (clients[client_index].socket == -1) 
        return;

    // Message 구조체 초기화
    Message m;
    memset(&m,0,sizeof(m));
    m.type = type;
    if (content)
        strncpy(m.content, content, sizeof(m.content)-1);
    if (sender)  {
        strncpy(m.user_id, sender,  sizeof(m.user_id)-1);
        strncpy(m.nickname, sender,  sizeof(m.nickname)-1);
    }
    m.room_id = room_id;
    m.timestamp = time(NULL);
    
    // 전송
    send(clients[client_index].socket, &m, sizeof(m), 0);
}

void broadcast_message(MessageType type, const char* content, const char* sender, int exclude_client, int room_id) {
    pthread_mutex_lock(&clients_mutex);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (i == exclude_client) // 제외 클라이언트 건너뜀
            continue;                 
        if (clients[i].socket == -1) // 비활성 슬롯 건너뜀
            continue;            
        if (!clients[i].logged_in) // 로그인한 사용자만 대상
            continue;              

        if (room_id == 0) {
            // 공개 채팅방에만
            if (clients[i].room_id == 0) {
                send_message_to_client(i, type, content, sender, 0);
            }
        } else {
            // 특정 채팅방에만
            if (clients[i].room_id == room_id) {
                send_message_to_client(i, type, content, sender, room_id);
            }
        }
    }
    pthread_mutex_unlock(&clients_mutex);
}

// 클라이언트 제거
void remove_client(int client_index) {
    int was_logged = 0, rid = 0, upk = 0;

    pthread_mutex_lock(&clients_mutex);
    if (clients[client_index].socket != -1) {
        close(clients[client_index].socket);
        clients[client_index].socket = -1;
        
        was_logged = clients[client_index].logged_in;
        rid = clients[client_index].room_id;
        upk = clients[client_index].user_pk_id;

        // 구조체 변수 초기화
        clients[client_index].logged_in = 0;
        clients[client_index].room_id   = 0;
        clients[client_index].user_id[0] = '\0';
        clients[client_index].nickname[0] = '\0';
        clients[client_index].ip_address[0] = '\0';
    }
    pthread_mutex_unlock(&clients_mutex);

    if(was_logged && rid > 0) // 락 해제 후 DB 호출
        db_leave_chatroom_user(rid, upk);
}

void signal_handler(int sig) {
    (void)sig;
    printf("\n서버 종료 신호 수신, 정리 중...\n");
    cleanup_server();
    exit(0);
}

void cleanup_server(void) {
    // 모든 클라에 종료 통지
    Message shut = {0}; shut.type=MSG_ERROR;
    strncpy(shut.content,"서버가 종료됩니다.", sizeof(shut.content)-1);
    pthread_mutex_lock(&clients_mutex);
    for (int i=0;i<MAX_CLIENTS;i++){
        if (clients[i].socket!=-1){
            send(clients[i].socket,&shut,sizeof(shut),0);
            close(clients[i].socket);
            clients[i].socket=-1;
        }
    }
    pthread_mutex_unlock(&clients_mutex);
    if (server_socket!=-1) { close(server_socket); server_socket=-1; }
    db_disconnect();
    pthread_mutex_destroy(&clients_mutex);
}

// ── DB & 유틸 ──
void db_connect(void) {
    conn = mysql_init(NULL);
    if (!conn) { fprintf(stderr,"mysql_init 실패\n"); exit(1); }
    if (!mysql_real_connect(conn, DB_HOST, DB_USER, DB_PASS, DB_NAME, DB_PORT, DB_SOCKET, DB_CLIENT_FLAGS)) {
        fprintf(stderr,"MySQL 연결 실패: %s\n", mysql_error(conn));
        exit(1);
    }
    mysql_set_character_set(conn, "utf8mb4");
}

void db_disconnect(void) {
    if (conn) { mysql_close(conn); conn=NULL; }
}

int db_load_public_chat_room_id(void) {
    // 성공시에 0 반환
    if (mysql_query(conn,"SELECT room_id FROM chatroom WHERE room_type=0 LIMIT 1")) 
        return -1;

    MYSQL_RES* res = mysql_store_result(conn);
    if (!res) 
        return -1;

    MYSQL_ROW row = mysql_fetch_row(res);
    if (row) 
        g_public_chat_room_id = atoi(row[0]);

    mysql_free_result(res);
    return (g_public_chat_room_id != -1)?0:-1;
}

// 비밀번호 해시화
void hash_password_sha256(const char* password, char* out_hex) { // 원본 비밀번호, 버퍼
    unsigned char h[SHA256_DIGEST_LENGTH]; // 실제 SHA-256 결과(32바이트)
    SHA256_CTX c; // SHA 계산 중간 상태 보관 구조체

    SHA256_Init(&c); // 구조체 초기화
    SHA256_Update(&c, password, strlen(password)); // 데이터 추가
    SHA256_Final(h, &c); // 누적된 데이터로 SHA-256 해시를 생성 후 h[32]에 저장

    for (int i=0;i<SHA256_DIGEST_LENGTH;i++) 
        sprintf(out_hex+i*2, "%02x", h[i]); // h의 각 바이트를 16진수로 변환 후 out_hex에 저장
    out_hex[SHA256_DIGEST_LENGTH*2] = '\0'; // 마지막 \0으로 종료
}

int db_register_user(const char* user_id, const char* passhash, const char* nickname) {
    char q[BUFFER_SIZE*2];

    snprintf(q,sizeof(q),"SELECT pk_id FROM user WHERE id='%s'", user_id);
    if (mysql_query(conn,q)) {
        fprintf(stderr, "[DB] SELECT 실패: %s\n", mysql_error(conn));
        return -1;
    }

    MYSQL_RES* res=mysql_store_result(conn); // SELECT 문 결과를 받기
    if (res && mysql_num_rows(res)>0)  // 결과의 총 행(row) 수 구하기
    { 
        mysql_free_result(res); return -2;  // 결과 메모리 해제
    }
    if (res) 
        mysql_free_result(res); // 결과 메모리 해제

    snprintf(q,sizeof(q),
        "INSERT INTO user (id,password,nickname,created_at) VALUES ('%s','%s','%s',%ld)",
        user_id, passhash, nickname, (long)time(NULL));
        
    if (mysql_query(conn,q)) {
        fprintf(stderr, "[DB] INSERT 실패: %s\n쿼리: %s\n", mysql_error(conn), q);
        return -1;
    }

    return 0;
}

int db_authenticate_user(const char* user_id, const char* passhash, int* pk_id_out, char* nickname_out) {
    char q[BUFFER_SIZE*2];
    snprintf(q,sizeof(q),"SELECT pk_id,nickname FROM user WHERE id='%s' AND password='%s'", user_id, passhash);

    if (mysql_query(conn,q)) 
        return 0;

    MYSQL_RES* res=mysql_store_result(conn); 
    if (!res) 
        return 0;

    int ok=0; 
    MYSQL_ROW row;
    if ((row = mysql_fetch_row(res)) != NULL) {
        *pk_id_out = atoi(row[0]);
        strncpy(nickname_out, row[1], USERNAME_SIZE-1);
        ok=1;
    }
    mysql_free_result(res);
    return ok;
}

int db_update_user_info(int user_pk_id, const char* new_user_id, const char* new_passhash) {
    char q[BUFFER_SIZE*2]; 

    // mysql statement 준비
    MYSQL_STMT* stmt = mysql_stmt_init(conn);

    // 실패시 -1 리턴
    if (!stmt) 
        return -1;
    // 바인딩 될 쿼리 준비
    if (new_user_id && new_passhash)
        snprintf(q,sizeof(q),"UPDATE user SET id=?, password=? WHERE pk_id=?");
    else if (new_user_id)
        snprintf(q,sizeof(q),"UPDATE user SET id=? WHERE pk_id=?");
    else if (new_passhash)
        snprintf(q,sizeof(q),"UPDATE user SET password=? WHERE pk_id=?");
    else { 
        mysql_stmt_close(stmt); 
        return 0; 
    }
    // 쿼리와 함께 준비
    if (mysql_stmt_prepare(stmt, q, strlen(q)))
    { 
        mysql_stmt_close(stmt); 
        return -1; 
    }

    // 바인드 내용
    MYSQL_BIND b[3]; 
    memset(b,0,sizeof(b));
    int bi=0;
    if (new_user_id)
    { 
        b[bi].buffer_type=MYSQL_TYPE_STRING; 
        b[bi].buffer=(char*)new_user_id; 
        b[bi].buffer_length=strlen(new_user_id); 
        bi++; 
    }
    if (new_passhash)
    { 
        b[bi].buffer_type=MYSQL_TYPE_STRING; 
        b[bi].buffer=(char*)new_passhash;
        b[bi].buffer_length=strlen(new_passhash); 
        bi++; 
    }
    b[bi].buffer_type=MYSQL_TYPE_LONG; 
    b[bi].buffer=(char*)&user_pk_id; 
    bi++;

    if (mysql_stmt_bind_param(stmt,b))
    {
        mysql_stmt_close(stmt);
        return -1; 
    }
    if (mysql_stmt_execute(stmt)){
        int err = mysql_stmt_errno(stmt);
        mysql_stmt_close(stmt);

        if (err==1062) 
            return -2; // 중복된 id
        
            return -1;
    }
    mysql_stmt_close(stmt);
    return 0;
}

int db_create_room(const char* room_name, int room_type, int creator_pk_id, int* room_id_out) {
    char q[BUFFER_SIZE*2];
    snprintf(q,sizeof(q),"SELECT room_id FROM chatroom WHERE room_name='%s'", room_name);

    if (mysql_query(conn,q)) 
        return -1; // 실패
    
    // 결과 저장 및 해제
    MYSQL_RES* res = mysql_store_result(conn); // 결과 저장
    // 중복인 경우
    if (res && mysql_num_rows(res)>0)
    { 
        mysql_free_result(res); // 결과 해제
        return -2;
    }
    if (res) 
        mysql_free_result(res); // 결과 해제

    // 방 생성
    snprintf(q,sizeof(q),
        "INSERT INTO chatroom (room_name,room_type,creator_id,created_at) VALUES ('%s',%d,%d,%ld)",
        room_name, room_type, creator_pk_id, (long)time(NULL));
    if (mysql_query(conn,q)) 
        return -1; // 실패

    // 직전 INSERT 문의 시작된 필드의 AUTO_INCREMENT인 PrimaryKey 반환
    *room_id_out = (int)mysql_insert_id(conn);

    return 0; // 성공
}

int db_join_chatroom_user(const char* room_name, int user_pk_id, int* out_room_id) {
    if (!room_name || !*room_name) return -3;

    char esc_name[USERNAME_SIZE*2 + 1];
    mysql_real_escape_string(conn, esc_name, room_name, strlen(room_name));

    // 1) room_name -> room_id 조회
    char q[BUFFER_SIZE*2];
    snprintf(q, sizeof(q),
             "SELECT room_id FROM chatroom WHERE room_name='%s' LIMIT 1",
             esc_name);

    if (mysql_query(conn, q) != 0) return -1;

    MYSQL_RES* res = mysql_store_result(conn);
    if (!res) return -1;

    MYSQL_ROW row = mysql_fetch_row(res);
    if (!row) { mysql_free_result(res); return -3; } // 방 없음
    int room_id = atoi(row[0]);
    mysql_free_result(res);

    // 2) 바로 INSERT ... (중복은 UNIQUE로 차단)
    snprintf(q, sizeof(q),
             "INSERT INTO chatroom_user (room_id, user_id, joined_at) "
             "VALUES (%d, %d, %ld)",
             room_id, user_pk_id, (long)time(NULL));

    if (mysql_query(conn, q) != 0) {
        unsigned int err = mysql_errno(conn);
        if (err == 1062) return -2; // 이미 입장
        return -1;                          // 기타 DB 오류
    }

    if (out_room_id) *out_room_id = room_id;
    return 0;
}

// chatroom_user 제외
int db_leave_chatroom_user(int room_id, int user_pk_id) {
    char q[BUFFER_SIZE];
    snprintf(q,sizeof(q),"DELETE FROM chatroom_user WHERE room_id=%d AND user_id=%d", room_id, user_pk_id);
    if (mysql_query(conn,q)) return -1;
    return 0;
}

int db_insert_chat_message(int room_id, int sender_pk_id, const char* content) {
    char esc[BUFFER_SIZE*2+1];
    mysql_real_escape_string(conn, esc, content, strlen(content));
    char q[BUFFER_SIZE*2];
    snprintf(q,sizeof(q),
        "INSERT INTO chat_message (room_id,sender_id,message,send_at) VALUES (%d,%d,'%s',%ld)",
        room_id, sender_pk_id, esc, (long)time(NULL));
    if (mysql_query(conn,q)) return -1;
    return 0;
}
