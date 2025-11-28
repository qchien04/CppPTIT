#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <unistd.h>

#define N 5
#define THINKING 2
#define HUNGRY 1
#define EATING 0
#define LEFT (phnum + 4) % N
#define RIGHT (phnum + 1) % N

int state[N];    // Tr?ng thái c?a t?ng tri?t gia
int phil[N] = { 0, 1, 2, 3, 4 }; // Ch? s? c?a t?ng tri?t gia

sem_t mutex;     // Semaphore ð? b?o v? vùng chia s?
sem_t S[N];      // Semaphore ð? qu?n l? các tri?t gia ðang ðói

// Ki?m tra xem tri?t gia có th? ãn không
void test(int phnum) {
    if (state[phnum] == HUNGRY && 
        state[LEFT] != EATING && 
        state[RIGHT] != EATING) {
        
        // Ð?t tr?ng thái thành EATING
        state[phnum] = EATING;

        // Gi? l?p th?i gian ãn
        sleep(2);
        
        printf("Philosopher %d takes fork %d and %d\n",
               phnum + 1, LEFT + 1, phnum + 1);
        printf("Philosopher %d is Eating\n", phnum + 1);

        // Ðánh th?c tri?t gia ðang ðói
        sem_post(&S[phnum]);
    }
}

// L?y ð?a
void take_fork(int phnum) {
    sem_wait(&mutex); // B?t ð?u vùng b?o v?

    // Ð?t tr?ng thái thành HUNGRY
    state[phnum] = HUNGRY;
    printf("Philosopher %d is Hungry\n", phnum + 1);

    // Ki?m tra kh? nãng ãn
    test(phnum);
    sem_post(&mutex); // K?t thúc vùng b?o v?

    // N?u không th? ãn, ch? cho ð?n khi ðý?c ðánh th?c
    sem_wait(&S[phnum]);
}

// Ð?t ð?a xu?ng
void put_fork(int phnum) {
    sem_wait(&mutex); // B?t ð?u vùng b?o v?

    // Ð?t tr?ng thái thành THINKING
    state[phnum] = THINKING;
    printf("Philosopher %d putting fork %d and %d down\n",
           phnum + 1, LEFT + 1, phnum + 1);
    printf("Philosopher %d is thinking\n", phnum + 1);

    // Ki?m tra các tri?t gia hàng xóm
    test(LEFT);
    test(RIGHT);
    sem_post(&mutex); // K?t thúc vùng b?o v?
}

// Hàm th?c thi cho m?i tri?t gia
void* philosopher(void* num) {
    int phnum = *((int*)num); // L?y ch? s? tri?t gia

    while (1) {
        sleep(1); // Suy ngh?

        take_fork(phnum); // L?y ð?a

        sleep(0); // Gi? l?p th?i gian ãn

        put_fork(phnum); // Ð?t ð?a xu?ng
    }
}

int main() {
    int i;
    pthread_t thread_id[N];

    // Kh?i t?o semaphore
    sem_init(&mutex, 0, 1);

    for (i = 0; i < N; i++) {
        sem_init(&S[i], 0, 0); // Kh?i t?o semaphore cho t?ng tri?t gia
    }

    for (i = 0; i < N; i++) {
        // T?o các lu?ng cho t?ng tri?t gia
        pthread_create(&thread_id[i], NULL, philosopher, &phil[i]);
        printf("Philosopher %d is thinking\n", i + 1);
    }

    for (i = 0; i < N; i++) {
        pthread_join(thread_id[i], NULL); // Ch? các lu?ng hoàn thành
    }

    return 0; // Tr? v? 0 ð? ch? ra r?ng chýõng tr?nh ð? k?t thúc thành công
}

