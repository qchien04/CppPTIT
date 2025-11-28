#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <unistd.h>

#define NUM_PHILOSOPHERS 5

pthread_t philosophers[NUM_PHILOSOPHERS];
pthread_mutex_t lock_mutex; // Mutex đảm bảo trong 1 thời điểm không có 2 tiến tình nào cùng truy cập vào vùng được bảo vệ
int chopstick[NUM_PHILOSOPHERS]; // Mảng đũa

int Test_and_Set(int *lock) {
    pthread_mutex_lock(&lock_mutex); // Bắt đầu bảo vệ không cho tiến trình khác thay đổi khóa
    int old_value = *lock; // Lưu giá trị cũ
    *lock = 1; // Đánh dấu đũa đã được sử dụng
    pthread_mutex_unlock(&lock_mutex); // Kết thúc bảo vệ
    return old_value; // Trả về giá trị cũ (đã được sử dụng hay chưa)
}
// Hàm xử lý các tiến trình
void *philosopher(void *num) {
    int id = *(int *)num;

    while (1) {
        // Nghĩ
        printf("Triet gia %d dang nghi.\n\n", id);
        sleep(3); //Thời gian suy nghĩ

        while (1) {
            int left_chopstick_log=-1;// biến ghi lịch sử giá trị đũa bên trái nếu trong trường hợp đũa bên phải đã được sử dụng

            // kiểm tra nếu đũa trái chưa được sử dụng
            if (Test_and_Set(&chopstick[id]) == 0){
                left_chopstick_log=0; //điều kiện đúng thì nghĩa rằng đũa thứ id ban đầu chưa có ai dùng

                // kiểm tra nếu đũa phải chưa được sử dụng
                if(Test_and_Set(&chopstick[(id + 1) % NUM_PHILOSOPHERS]) == 0) {
                    printf("Triet gia %d lay dua %d va %d.\n\n", id, id, (id + 1) % NUM_PHILOSOPHERS);
                    // nếu thỏa mãn 2 đũa không ai dùng thì break
                    break;
                }
            }

            //trả lại trạng thái ban đầu của đũa thứ id
            if(left_chopstick_log!=-1)
                chopstick[id] = left_chopstick_log;
        }
        // Ăn
        printf("Triet gia %d dang an.\n\n", id);
        sleep(3); // Thời gian an

        // Đặt đũa xuống
        printf("Triet gia %d dat dua %d va %d xuong.\n\n", id, id, (id + 1) % NUM_PHILOSOPHERS);
        chopstick[id] = 0;
        chopstick[(id + 1) % NUM_PHILOSOPHERS] = 0;
    }
}

int main() {
    // Khởi tạo đũa
    int i;
    for (i = 0; i < NUM_PHILOSOPHERS; i++) {
        chopstick[i] = 0; // =0 có nghĩa rằng chiếc đũa này chưa được sử dụng
    }

    // Tạo các tiến trình cho từng triết gia
    int philosopher_ids[NUM_PHILOSOPHERS];
    for (i= 0; i < NUM_PHILOSOPHERS; i++) {
        philosopher_ids[i] = i;
        pthread_create(&philosophers[i], NULL, philosopher, &philosopher_ids[i]);
    }

    // BẮt đầu chạy các tiến trình
    for (i = 0; i < NUM_PHILOSOPHERS; i++) {
        pthread_join(philosophers[i], NULL);
    }

    return 0;
}
