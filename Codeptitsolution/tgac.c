#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <unistd.h>

#define NUM_PHILOSOPHERS 5

pthread_t philosophers[NUM_PHILOSOPHERS];
pthread_mutex_t lock_mutex; // Mutex ð?m b?o trong 1 th?i ði?m không có 2 ti?n t?nh nào cùng truy c?p vào vùng ðý?c b?o v?
int chopstick[NUM_PHILOSOPHERS]; // M?ng ð?a

int Test_and_Set(int *lock) {
    pthread_mutex_lock(&lock_mutex); // B?t ð?u b?o v? không cho ti?n tr?nh khác thay ð?i khóa
    int old_value = *lock; // Lýu giá tr? c?
    *lock = 1; // Ðánh d?u ð?a ð? ðý?c s? d?ng
    pthread_mutex_unlock(&lock_mutex); // K?t thúc b?o v?
    return old_value; // Tr? v? giá tr? c? (ð? ðý?c s? d?ng hay chýa)
}
// Hàm x? l? các ti?n tr?nh
void *philosopher(void *num) {
    int id = *(int *)num;

    while (1) {
        // Ngh?
        printf("Triet gia %d dang nghi.\n\n", id);
        sleep(3); //Th?i gian suy ngh?

        while (1) {
            int left_chopstick_log=-1;// bi?n ghi l?ch s? giá tr? ð?a bên trái n?u trong trý?ng h?p ð?a bên ph?i ð? ðý?c s? d?ng

            // ki?m tra n?u ð?a trái chýa ðý?c s? d?ng
            if (Test_and_Set(&chopstick[id]) == 0){
                left_chopstick_log=0; //ði?u ki?n ðúng th? ngh?a r?ng ð?a th? id ban ð?u chýa có ai dùng

                // ki?m tra n?u ð?a ph?i chýa ðý?c s? d?ng
                if(Test_and_Set(&chopstick[(id + 1) % NUM_PHILOSOPHERS]) == 0) {
                    printf("Triet gia %d lay dua %d va %d.\n\n", id, id, (id + 1) % NUM_PHILOSOPHERS);
                    // n?u th?a m?n 2 ð?a không ai dùng th? break
                    break;
                }
            }

            //tr? l?i tr?ng thái ban ð?u c?a ð?a th? id
            if(left_chopstick_log!=-1)
                chopstick[id] = left_chopstick_log;
        }
        // Ãn
        printf("Triet gia %d dang an.\n\n", id);
        sleep(3); // Th?i gian an

        // Ð?t ð?a xu?ng
        printf("Triet gia %d dat dua %d va %d xuong.\n\n", id, id, (id + 1) % NUM_PHILOSOPHERS);
        chopstick[id] = 0;
        chopstick[(id + 1) % NUM_PHILOSOPHERS] = 0;
    }
}

int main() {
    // Kh?i t?o ð?a
    int i;
    for (i = 0; i < NUM_PHILOSOPHERS; i++) {
        chopstick[i] = 0; // =0 có ngh?a r?ng chi?c ð?a này chýa ðý?c s? d?ng
    }

    // T?o các ti?n tr?nh cho t?ng tri?t gia
    int philosopher_ids[NUM_PHILOSOPHERS];
    for (i= 0; i < NUM_PHILOSOPHERS; i++) {
        philosopher_ids[i] = i;
        pthread_create(&philosophers[i], NULL, philosopher, &philosopher_ids[i]);
    }

    // B?t ð?u ch?y các ti?n tr?nh
    for (i = 0; i < NUM_PHILOSOPHERS; i++) {
        pthread_join(philosophers[i], NULL);
    }

    return 0;
}

