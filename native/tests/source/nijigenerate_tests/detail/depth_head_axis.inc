void testDepthBoneHeadRestAxis() {
    using nijigenerate::commands::depth::bone::detail::buildDepthRigRuntime;
    using nijigenerate::commands::depth::bone::detail::transformPoint;
    using nijigenerate::compat::RetainedString;
    using nijigenerate::ext::nodes::ExDepthRigRoot;
    using nijigenerate::ext::nodes::ngCreateDepthBone;
    using nicxlive::core::math::Vec3;
    const auto root = ExDepthRigRoot::create();
    const auto neck = ngCreateDepthBone(root, RetainedString::fromStaticLiteral("support"),
        Vec3{10, 20, 5}, Vec3{10, 18, 5});
    const auto head = ngCreateDepthBone(neck, RetainedString::fromStaticLiteral("pivot"),
        Vec3{10, 18, -35}, Vec3{10, -82, -15});
    // A separately fitted neck pivot can be very close to the look pivot.
    head->localTransform.translation = {-1.5f, -2.5f, -40.0f};
    head->allowParentToTargets = false;
    head->localTransform.rotation.y = 0.7f;
    head->localTransform.update();
    head->transformChanged();
    const auto pose = [&] { return buildDepthRigRuntime(root).at(head->getUUID()); };
    const auto yaw = pose();
    require(near(yaw->restHead.x, 8.5f) && near(yaw->restHead.y, 17.5f) && near(yaw->restHead.z, -35.0f),
        RetainedString::fromStaticLiteral("Head must keep the fitted look pivot"));
    const Vec3 point{30, -20, 15};
    const auto turned = transformPoint(yaw->skinMatrix, point);
    require(!near(turned.x, point.x) && near(turned.y, point.y),
        RetainedString::fromStaticLiteral("Yaw about a vertical head axis must not move the face vertically"));

    head->restTail.x = 16.0f;
    const auto tilted = pose();
    require(near(tilted->restTail.x, 14.5f) && near(tilted->restTail.y, -82.5f) && near(tilted->restTail.z, -35.0f),
        RetainedString::fromStaticLiteral("Head must preserve the authored planar tilt at the fitted pivot"));

    const auto usesParent = [&] {
        const auto bone = pose();
        return near(bone->restTail.x, 7.0f) && near(bone->restTail.y, 15.0f) && near(bone->restTail.z, -35.0f);
    };
    head->restTail = head->restHead;
    require(usesParent(), RetainedString::fromStaticLiteral("A degenerate Head axis must retain the parent fallback"));
    head->boneId = RetainedString::fromStaticLiteral("Head");
    head->setName(head->boneId.toNullableString());
    head->restTail = {10, -82, -15};
    const auto named = pose();
    head->allowParentToTargets = true;
    require(usesParent(), RetainedString::fromStaticLiteral("An inheriting terminal must follow its parent"));
    head->allowParentToTargets = false;
    head->boneId = RetainedString::fromStaticLiteral("other");
    head->setName(head->boneId.toNullableString());
    const auto renamed = pose();
    require(near(named->restTail.y, -82.5f) && near(renamed->restTail.y, named->restTail.y),
        RetainedString::fromStaticLiteral("Renaming a terminal bone must preserve its authored axis"));
    const auto child = ngCreateDepthBone(head, RetainedString::fromStaticLiteral("tip"),
        Vec3{10, -82, -15}, Vec3{12, -90, -15});
    child->localTransform.translation = {20, 0, 5};
    child->localTransform.update();
    child->transformChanged();
    const auto connected = pose();
    require(near(connected->restTail.x, 28.5f) && near(connected->restTail.y, 17.5f),
        RetainedString::fromStaticLiteral("A connected bone must use the child pivot in the rest plane"));
}
