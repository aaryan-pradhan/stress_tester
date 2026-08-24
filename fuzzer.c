#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <signal.h>

#define PORT 5000
#define BUFFER_SIZE 65536
#define RESPONSE_SIZE (BUFFER_SIZE * 3 + 1024) 
#define READ_END 0
#define WRITE_END 1

// FIX 1: Prevent pipe read loop from deadlocking when buffer fills up
void read_from_pipe(int fd, char* buffer) {
    int bytes_read = 0, total_bytes = 0;
    while (total_bytes < BUFFER_SIZE - 1 && 
          (bytes_read = read(fd, buffer + total_bytes, BUFFER_SIZE - total_bytes - 1)) > 0) {
        total_bytes += bytes_read;
    }
    buffer[total_bytes] = '\0';
}

int compile_binary(const char* source, const char* output) {
    pid_t pid = fork();
    if (pid == 0) {
        execlp("g++", "g++", "-O2", source, "-o", output, NULL);
        perror("Exec failed");
        exit(1); 
    } else if (pid > 0) {
        int status;
        waitpid(pid, &status, 0);
        return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
    }
    return -1; 
}

void handle_client(int client_socket) {
    char ticket_id[256] = {0};
    char response[RESPONSE_SIZE] = {0};
    
    int bytes_read = read(client_socket, ticket_id, sizeof(ticket_id) - 1);
    if (bytes_read <= 0) exit(1);
    
    ticket_id[strcspn(ticket_id, "\r\n")] = 0; 
    printf("Received request for Ticket #%s\n", ticket_id);

    char sandbox_dir[512];
    snprintf(sandbox_dir, sizeof(sandbox_dir), "temp_ticket_%s", ticket_id);
    
    printf("Stepping into sandbox: %s\n", sandbox_dir);
    if (chdir(sandbox_dir) != 0) {
        snprintf(response, sizeof(response), "SERVER ERROR: Could not find sandbox");
        write(client_socket, response, strlen(response));
        close(client_socket);
        exit(1);
    }
if (compile_binary("gen.cpp", "gen.out") != 0) {
        snprintf(response, sizeof(response), "COMPILATION ERROR: The AI's Generator code failed to compile.");
        write(client_socket, response, strlen(response));
        close(client_socket);
        exit(1);
    }
    
    if (compile_binary("brute.cpp", "brute.out") != 0) {
        snprintf(response, sizeof(response), "COMPILATION ERROR: The AI's Brute Force code failed to compile.");
        write(client_socket, response, strlen(response));
        close(client_socket);
        exit(1);
    }
    
    if (compile_binary("user.cpp", "user.out") != 0) {
        snprintf(response, sizeof(response), "COMPILATION ERROR: Your submitted C++ code failed to compile. Check for invisible characters.");
        write(client_socket, response, strlen(response));
        close(client_socket);
        exit(1);
    }
    
        for (int i = 1; i <= 100; i++) {
        int gen_fd[2], user_in[2], user_out[2], brute_in[2], brute_out[2];
        char testcase[BUFFER_SIZE], user_ans[BUFFER_SIZE], brute_ans[BUFFER_SIZE];

        // --- GENERATOR ---
        pipe(gen_fd);
        pid_t gen_pid = fork();
        if (gen_pid == 0) {
            dup2(gen_fd[WRITE_END], STDOUT_FILENO); 
            close(gen_fd[READ_END]); close(gen_fd[WRITE_END]); 
            alarm(2); 
            execlp("./gen.out", "gen.out", NULL); 
            exit(1);
        }
        close(gen_fd[WRITE_END]); 
        read_from_pipe(gen_fd[READ_END], testcase);
        close(gen_fd[READ_END]); 
        
        // FIX 2: Catch Generator timeouts immediately to prevent 200s hang!
        int gen_status;
        waitpid(gen_pid, &gen_status, 0); 
        if (WIFSIGNALED(gen_status)) {
            snprintf(response, sizeof(response), "GENERATOR ERROR (Signal %d) on Test #%d", WTERMSIG(gen_status), i);
            write(client_socket, response, strlen(response));
            close(client_socket);
            exit(0);
        }

        // --- USER & BRUTE ---
        pipe(user_in); pipe(user_out);
        pipe(brute_in); pipe(brute_out);

        pid_t user_pid = fork();
        if (user_pid == 0) {
            dup2(user_in[READ_END], STDIN_FILENO);   
            dup2(user_out[WRITE_END], STDOUT_FILENO); 
            close(user_in[READ_END]); close(user_in[WRITE_END]); 
            close(user_out[READ_END]); close(user_out[WRITE_END]);
            close(brute_in[READ_END]); close(brute_in[WRITE_END]);
            close(brute_out[READ_END]); close(brute_out[WRITE_END]);
            alarm(2); 
            execlp("./user.out", "user.out", NULL); 
            exit(1);
        }

        pid_t brute_pid = fork();
        if (brute_pid == 0) {
            dup2(brute_in[READ_END], STDIN_FILENO);
            dup2(brute_out[WRITE_END], STDOUT_FILENO);
            close(user_in[READ_END]); close(user_in[WRITE_END]); 
            close(user_out[READ_END]); close(user_out[WRITE_END]);
            close(brute_in[READ_END]); close(brute_in[WRITE_END]);
            close(brute_out[READ_END]); close(brute_out[WRITE_END]);
            alarm(2);
            execlp("./brute.out", "brute.out", NULL); 
            exit(1);
        }

        close(user_in[READ_END]); close(brute_in[READ_END]);
        close(user_out[WRITE_END]); close(brute_out[WRITE_END]);
        
        write(user_in[WRITE_END], testcase, strlen(testcase));
        write(brute_in[WRITE_END], testcase, strlen(testcase));
        close(user_in[WRITE_END]); close(brute_in[WRITE_END]); 

        read_from_pipe(user_out[READ_END], user_ans);
        read_from_pipe(brute_out[READ_END], brute_ans);
        close(user_out[READ_END]); close(brute_out[READ_END]);
        
        int user_status, brute_status;
        waitpid(user_pid, &user_status, 0);
        waitpid(brute_pid, &brute_status, 0);

        // FIX 3: Catch both User and Brute force errors
        if (WIFSIGNALED(user_status) || WIFSIGNALED(brute_status)) {
            int sig = WIFSIGNALED(user_status) ? WTERMSIG(user_status) : WTERMSIG(brute_status);
            const char* name = WIFSIGNALED(user_status) ? "User Code" : "Brute Force";
            
            if (sig == SIGALRM) {
                snprintf(response, sizeof(response), "TIME LIMIT EXCEEDED (2s) in %s on Test #%d\n\n[TEST CASE]\n%s", name, i, testcase);
            } else {
                snprintf(response, sizeof(response), "RUNTIME ERROR (Signal %d) in %s on Test #%d\n\n[TEST CASE]\n%s", sig, name, i, testcase);
            }
            write(client_socket, response, strlen(response));
            close(client_socket);
            exit(0); 
        }

        // COMPARE
        if (strcmp(user_ans, brute_ans) != 0) {
            snprintf(response, sizeof(response), "WRONG ANSWER on Test #%d\n\n[TEST CASE]\n%s\n[YOUR OUTPUT]\n%s\n[CORRECT OUTPUT]\n%s", i, testcase, user_ans, brute_ans);
            write(client_socket, response, strlen(response));
            close(client_socket);
            exit(0); 
        }
    }

    printf("Ticket %s passed all 100 tests.\n", ticket_id);
    snprintf(response, sizeof(response), "ACCEPTED! Passed 100 rigorous stress tests.");
    write(client_socket, response, strlen(response));

    close(client_socket);
    exit(0); 
}

int main() {
    int server_fd, client_socket;
    struct sockaddr_in address;

    if ((server_fd = socket(AF_INET, SOCK_STREAM, 0)) == 0) {
        perror("Socket failed"); exit(1);
    }
    
    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    address.sin_family = AF_INET;
    address.sin_addr.s_addr = INADDR_ANY;
    address.sin_port = htons(PORT);

    if (bind(server_fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
        perror("Bind failed"); exit(1);
    }

    if (listen(server_fd, 10) < 0) {
        perror("Listen failed"); exit(1);
    }

    printf("⚡ C TCP Fuzzer Engine running on Port %d\n", PORT);

    while (1) {
        int addrlen = sizeof(address);
        client_socket = accept(server_fd, (struct sockaddr *)&address, (socklen_t*)&addrlen);
        if (client_socket < 0) continue;

        pid_t pid = fork();
        if (pid == 0) {
            close(server_fd); 
            handle_client(client_socket); 
        } else if (pid > 0) {
            close(client_socket); 
            waitpid(-1, NULL, WNOHANG); 
        }
    }
    return 0;
}