#include <stdio.h>
#include <stdlib.h>

struct Node {
    int data;
    struct Node* next;
};

struct Node* createNode(int data) {
    struct Node* newNode = (struct Node*)malloc(sizeof(struct Node));
    newNode->data = data;
    newNode->next = NULL;
    return newNode;
}

void addToFront(struct Node** head, int data) {
    struct Node* newNode = createNode(data);
    newNode->next = *head;
    *head = newNode;
}

void displayList(struct Node* head) {
    struct Node* current = head;
    while (current != NULL) {
        printf("%d ", current->data);
        current = current->next;
    }
    printf("\n");
}

void findMaxElement(struct Node* head) {
    if (head == NULL) {
        printf("Danh sách r?ng\n");
        return;
    }
    int max = head->data;
    int maxPosition = 0;
    int currentPosition = 0;
    struct Node* current = head;

    while (current != NULL) {
        if (current->data > max) {
            max = current->data;
            maxPosition = currentPosition;
        }
        current = current->next;
        currentPosition++;
    }
    printf("Ph?n t? l?n nh?t: %d, t?i v? trí: %d\n", max, maxPosition);
}

// Hàm xóa m?t ph?n t? v?i giá tr? x t? danh sách liên k?t
void deleteElement(struct Node** head, int x) {
    struct Node* temp = *head;
    struct Node* prev = NULL;

    if (temp != NULL && temp->data == x) {
        *head = temp->next;
        free(temp);
        return;
    }

    while (temp != NULL && temp->data != x) {
        prev = temp;
        temp = temp->next;
    }

    if (temp == NULL) {
        printf("Không t?m th?y ph?n t? %d trong danh sách\n", x);
        return;
    }

    // Xóa ph?n t?
    prev->next = temp->next;
    free(temp);
}

int main() {
    struct Node* head = NULL;
    int n, value, x;

    printf("Nh?p s? lý?ng ph?n t?: ");
    scanf("%d", &n);

    for (int i = 0; i < n; i++) {
        printf("Nh?p ph?n t? th? %d: ", i + 1);
        scanf("%d", &value);
        addToFront(&head, value);
    }

    printf("Danh sách liên k?t: ");
    displayList(head);

    findMaxElement(head);

    printf("Nh?p giá tr? ph?n t? c?n xóa: ");
    scanf("%d", &x);
    deleteElement(&head, x);

    printf("Danh sách liên k?t sau khi xóa ph?n t? %d: ", x);
    displayList(head);

    return 0;
}

